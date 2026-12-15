#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

#include <fmt/format.h>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/TopicAcknowledgeWhen.hpp>

#include <topics.hpp>

namespace pubsub_itc_fw {

/**
 * @brief What TopicSubscriberChannel needs its owning ApplicationThread to do.
 *
 * As with TopicPublisherHost, the channel decides *what* to send and defers the
 * actual send to its host, so it can be driven from a plain test thread as well as
 * from a real subscriber application (OAR, later the market-data programs).
 */
class TopicSubscriberChannelHost {
  public:
    virtual ~TopicSubscriberChannelHost() = default;

    virtual void topic_send_subscribe_request(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequest& request) = 0;
    virtual void topic_send_ack(ConnectionID connection_id, const pubsub_itc_fw::TopicAck& ack) = 0;
};

/**
 * @brief Reusable subscriber side of the topic pub/sub protocol.
 *
 * The client-side component named in topics.dsl. Owns the subscribe handshake,
 * receipt of TopicPage records, dedup by seq_no, delivery of fresh records to the
 * application, and acking. Since seq_no is a globally authoritative total order
 * (records are keyed by the sequencer's seq_no), dedup is trivial: any record whose
 * seq_no is at or below the last one already applied is discarded. This is what
 * makes at-least-once delivery behave as exactly-once for the application across a
 * reconnect or failover seam, with no coordination on the publisher side.
 *
 * A record is acknowledged once it has been delivered, or, with TopicAcknowledgeWhen::Finished, once the application has
 * said through finish_through() that it has finished with it. In the second case the publisher is never told of a
 * record the application has not finished with. The publisher takes the record a subscription starts after as the
 * subscriber's position too, so a new subscription asks for the records after the last one finished with. The records
 * delivered already but not finished with are then sent a second time, and discarded by their numbers.
 *
 * Not thread-safe: all calls must come from the owning ApplicationThread.
 */
class TopicSubscriberChannel {
  public:
    // Delivered for each fresh (non-duplicate) record, as decoded from its page: its number, message type, time,
    // message, and who it concerns. The record points into the page, so it is valid only for the call.
    using RecordSink = std::function<void(const pubsub_itc_fw::TopicRecordView& record)>;

    // Records applied between TopicAcks. The ack is a coarse truncation cursor (F2),
    // not a per-page or flow-control signal, so it is sent every N records, not per page.
    static constexpr int default_ack_interval = 8;

    TopicSubscriberChannel(TopicSubscriberChannelHost& host, std::string subscriber_id, std::string topic_name, int64_t from_seq_no, RecordSink sink,
                           int ack_interval = default_ack_interval, TopicAcknowledgeWhen acknowledge_when = TopicAcknowledgeWhen::Delivered)
        : host_(host)
        , subscriber_id_(std::move(subscriber_id))
        , topic_name_(std::move(topic_name))
        , last_applied_seq_no_(from_seq_no)
        , last_finished_seq_no_(from_seq_no)
        , last_acknowledged_seq_no_(from_seq_no)
        , sink_(std::move(sink))
        , ack_interval_(ack_interval)
        , acknowledge_when_(acknowledge_when) {}

    [[nodiscard]] bool subscribe_ack_received() const {
        return subscribe_ack_received_;
    }
    [[nodiscard]] int64_t accepted_from_seq_no() const {
        return accepted_from_seq_no_;
    }
    /// The newest record number the publisher's WAL held when it sent the last acknowledgement or page received, of any
    /// topic; 0 before the first. A subscriber is this many records behind the publisher, less last_applied_seq_no().
    [[nodiscard]] int64_t publisher_newest_seq_no() const {
        return publisher_newest_seq_no_;
    }

    [[nodiscard]] int64_t last_applied_seq_no() const {
        return last_applied_seq_no_;
    }

    /// The last record the application has said it has finished with, or the one the records were last asked for after, if
    /// that is later. Of use only with TopicAcknowledgeWhen::Finished.
    [[nodiscard]] int64_t last_finished_seq_no() const {
        return last_finished_seq_no_;
    }

    /**
     * @brief The application has finished with every record up to and including @p seq_no. For a channel that acknowledges
     *        what is finished with (TopicAcknowledgeWhen::Finished).
     *
     * The publisher is told at once if every record delivered is now finished with, so that in a quiet period it does not
     * take the subscriber to be behind. Otherwise it is told each time the number has moved on by ack_interval. A number no
     * higher than the last one given changes nothing.
     *
     * @param[in] seq_no                A record that has been delivered.
     * @param[in] serving_connection_id The connection to the publisher that is sending the records, or a connection that is
     *                                  not valid if there is none. Nothing is sent then, and the next subscription tells
     *                                  the publisher instead.
     */
    void finish_through(int64_t seq_no, ConnectionID serving_connection_id) {
        if (acknowledge_when_ != TopicAcknowledgeWhen::Finished) {
            throw PreconditionAssertion("TopicSubscriberChannel::finish_through: this channel acknowledges records as they are delivered", __FILE__, __LINE__);
        }
        if (seq_no > last_applied_seq_no_) {
            throw PreconditionAssertion(
                fmt::format("TopicSubscriberChannel::finish_through: record {} has not been delivered; the last was {}", seq_no, last_applied_seq_no_),
                __FILE__, __LINE__);
        }
        if (seq_no <= last_finished_seq_no_) {
            return;
        }
        last_finished_seq_no_ = seq_no;
        const bool all_finished = last_finished_seq_no_ == last_applied_seq_no_;
        if (all_finished || last_finished_seq_no_ - last_acknowledged_seq_no_ >= ack_interval_) {
            acknowledge_finished(serving_connection_id);
        }
    }

    /**
     * @brief Makes @p seq_no the channel's position: the next subscription asks for the records after it, and they are
     *        delivered even if they have been delivered before.
     *
     * Can be called while a record is being delivered; the rest of its page is then not delivered. The caller closes the
     * connections on which the records were arriving, and passes the channel nothing more that came on them: a page sent
     * for the earlier subscription may hold records further on, and applying it would pass over the records between.
     *
     * @param[in] seq_no The record to start after; 0 for the oldest the publisher has. It counts as finished with.
     */
    void restart_after(int64_t seq_no) {
        last_applied_seq_no_ = seq_no;
        last_finished_seq_no_ = seq_no;
        last_acknowledged_seq_no_ = seq_no;
        records_since_ack_ = 0;
        restarted_during_page_ = true;
    }

    /// Send the TopicSubscribeRequest once the connection is up. It asks for the records after the last one already
    /// applied, or finished with if that is what is acknowledged, so a subscriber that connects again, to the same
    /// publisher or to the other one of the pair, carries on from where it was; on the first connection that is the
    /// from_seq_no it was constructed with.
    void on_connected(ConnectionID connection_id) {
        connection_id_ = connection_id;
        pubsub_itc_fw::TopicSubscribeRequest request{};
        request.subscriber_id = subscriber_id_;
        request.topic_name = topic_name_;
        request.from_seq_no = acknowledge_when_ == TopicAcknowledgeWhen::Finished ? last_finished_seq_no_ : last_applied_seq_no_;
        request.role = pubsub_itc_fw::TopicChannelRole::Data; // control channel arrives in a later step
        host_.topic_send_subscribe_request(connection_id, request);
    }

    void on_subscribe_ack(const pubsub_itc_fw::TopicSubscribeAckView& view) {
        accepted_from_seq_no_ = view.accepted_from_seq_no;
        subscribe_ack_received_ = true;
        if (view.newest_seq_no > publisher_newest_seq_no_) {
            publisher_newest_seq_no_ = view.newest_seq_no;
        }
    }

    /**
     * @brief As on_subscribe_ack(), for a subscriber connected to more than one publisher.
     *
     * A publisher that has just become the leader answers a request made when the connection was made, perhaps hours ago,
     * and takes the subscriber to be where it was then. If more has been finished with since, it is told so now.
     *
     * @param[in] connection_id The connection the TopicSubscribeAck arrived on.
     * @param[in] view          The TopicSubscribeAck.
     */
    void on_subscribe_ack_from(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeAckView& view) {
        on_subscribe_ack(view);
        if (acknowledge_when_ == TopicAcknowledgeWhen::Finished && last_finished_seq_no_ > view.accepted_from_seq_no) {
            acknowledge_finished(connection_id);
        }
    }

    /**
     * @brief As on_page(), for a subscriber connected to more than one publisher: the acknowledgement goes
     *        back on the connection the page arrived on.
     *
     * @param connection_id  the connection the TopicPage arrived on.
     * @param payload        the TopicPage PDU payload bytes.
     * @param size           length of @p payload.
     * @param arena          decode arena for the page's record list.
     */
    void on_page_from(ConnectionID connection_id, const uint8_t* payload, size_t size, BumpAllocator& arena) {
        connection_id_ = connection_id;
        on_page(payload, size, arena);
    }

    /**
     * @brief Decode a TopicPage, deliver fresh records, and periodically ack.
     *
     * The TopicAck is a coarse truncation cursor (F2): it is sent once every
     * ack_interval fresh records, not per page, and does not pace delivery. With
     * TopicAcknowledgeWhen::Finished it is sent by finish_through() instead.
     *
     * @param payload  the TopicPage PDU payload bytes.
     * @param size     length of @p payload.
     * @param arena    decode arena for the page's record list.
     */
    void on_page(const uint8_t* payload, size_t size, BumpAllocator& arena) {
        pubsub_itc_fw::TopicPageView page{};
        size_t consumed = 0;
        size_t arena_needed = 0;
        if (!pubsub_itc_fw::decode(page, payload, size, consumed, arena, arena_needed)) {
            return;
        }
        if (page.newest_seq_no > publisher_newest_seq_no_) {
            publisher_newest_seq_no_ = page.newest_seq_no;
        }

        restarted_during_page_ = false;
        for (size_t index = 0; index < page.records.size; ++index) {
            const auto& record = page.records.data[index];
            if (record.seq_no <= last_applied_seq_no_) {
                continue; // dedup by seq_no: already applied
            }
            // Moved on before the record is delivered, so that the application can finish with the record, or restart the
            // channel elsewhere, while it is handling it.
            last_applied_seq_no_ = record.seq_no;
            ++records_since_ack_;
            sink_(record);
            if (restarted_during_page_) {
                return;
            }
        }

        if (acknowledge_when_ == TopicAcknowledgeWhen::Delivered && records_since_ack_ >= ack_interval_) {
            pubsub_itc_fw::TopicAck ack{};
            ack.last_seq_no = last_applied_seq_no_;
            host_.topic_send_ack(connection_id_, ack);
            records_since_ack_ = 0;
        }
    }

  private:
    void acknowledge_finished(ConnectionID serving_connection_id) {
        if (!serving_connection_id.is_valid()) {
            return;
        }
        pubsub_itc_fw::TopicAck ack{};
        ack.last_seq_no = last_finished_seq_no_;
        host_.topic_send_ack(serving_connection_id, ack);
        last_acknowledged_seq_no_ = last_finished_seq_no_;
    }

    TopicSubscriberChannelHost& host_;
    std::string subscriber_id_;
    std::string topic_name_;
    int64_t last_applied_seq_no_;
    int64_t last_finished_seq_no_;
    // The last number sent by acknowledge_finished().
    int64_t last_acknowledged_seq_no_;
    int64_t accepted_from_seq_no_ = -1;
    int64_t publisher_newest_seq_no_ = 0;
    bool subscribe_ack_received_ = false;
    RecordSink sink_;
    int ack_interval_;
    TopicAcknowledgeWhen acknowledge_when_;
    bool restarted_during_page_ = false;
    int records_since_ack_ = 0;
    ConnectionID connection_id_;
};

} // namespaces
