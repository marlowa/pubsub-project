#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/ExternalWalSubscriberRegistry.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>

#include <topics.hpp>

namespace pubsub_itc_fw {

/**
 * @brief What TopicPublisher needs its owning ApplicationThread to do.
 *
 * TopicPublisher is transport-agnostic: it decides *what* to send and *to whom*,
 * and defers the actual send/disconnect/pace to its host. The owning
 * ApplicationThread implements these by forwarding to its (protected) send_pdu,
 * request_writable_notification, and the reactor.
 */
class TopicPublisherHost {
  public:
    virtual ~TopicPublisherHost() = default;

    virtual void topic_send_subscribe_ack(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeAck& ack) = 0;
    virtual void topic_send_page(ConnectionID connection_id, int64_t seq_no, const pubsub_itc_fw::TopicPage& page) = 0;
    virtual void topic_send_not_leader(ConnectionID connection_id, const pubsub_itc_fw::TopicNotLeader& not_leader) = 0;
    virtual void topic_send_lagged(ConnectionID control_connection_id, const pubsub_itc_fw::TopicLagged& lagged) = 0;
    virtual void topic_disconnect(ConnectionID connection_id) = 0;

    /// Arm a one-shot on_connection_writable() for this connection (send pacing).
    virtual void topic_request_writable_notification(ConnectionID connection_id) = 0;

    /// Reclaim WAL disk below safe_seq_no (records every subscriber has consumed).
    virtual void topic_truncate_wal(int64_t safe_seq_no) = 0;
};

/**
 * @brief What a TopicRecord carries from one WAL entry, besides the entry's number, message type and time.
 *
 * Read from the entry by the publisher's RecordReader. The pointers point into the entry that was read, so
 * they are valid only as long as it is.
 */
struct PublishedRecordContents {
    /// The encoded message.
    const uint8_t* payload{nullptr};
    /// How many bytes the message has.
    size_t payload_size{0};
    /// The comp id of the member's session the record concerns; empty when it concerns none.
    std::string_view sender_comp_id;
    /// Whether origin_gateway_id holds a value.
    bool has_origin_gateway_id{false};
    /// Which gateway protocol the member's session used.
    int16_t origin_gateway_id{0};
    /// Whether the record repeats an execution report the member may already have been told about.
    bool poss_resend{false};
};

/**
 * @brief Reusable publisher side of the topic pub/sub protocol, for ONE topic.
 *
 * Each subscriber opens two connections to the publisher's single port: a **data**
 * channel (bulk record delivery) and a **control** channel (rare out-of-band
 * signals). Each connection is classified by the role field on its
 * TopicSubscribeRequest and correlated to the other by subscriber_id. The two
 * connections are one logical subscription: if either drops, the pair is torn down.
 * (The control channel is optional here -- a data-only subscriber still streams; a
 * stricter "control required" policy could be added later.)
 *
 * Data delivery is streamed straight from the WAL and paced by the TCP socket, not
 * by acks (see docs/pubsub/flow_control.md): each subscriber has its own
 * WalCursor and receives one TopicPage per on_connection_writable(). A page batches
 * up to max_records_per_page records (bounded also by an encoded-payload budget that
 * stays well under the outbound slab / decode arena), which amortises the epoll
 * writable round-trip over many records -- the dominant throughput cost. When only
 * one record is available (the live 1-at-a-time case) a page simply carries one, so
 * batching never adds latency. Catch-up and live records flow through the same cursor
 * path, so a live record must be in the WAL before notify_record_appended(). The
 * backlog for a slow subscriber lives in the WAL (a cursor position), not in memory.
 *
 * The publisher is given the WAL its records are written to, and the thread that owns the publisher is
 * the one that writes it. A subscriber has caught up when its cursor is where the next record will be
 * written, so the publisher never looks for a record in the part of the WAL not yet written. Looking
 * there would read every empty segment kept ready, which takes milliseconds.
 *
 * The WAL holds the records of every topic, and one topic may have a handful of records among
 * millions of others. So that looking for them does not hold up the owning thread, the publisher
 * reads at most max_records_read_per_turn WAL records for a subscriber at a time. If it has found
 * none of the topic's records by then, it asks to be told when the connection can be written to,
 * which is at once when nothing is waiting to be sent, and carries on from there; the thread
 * handles its other events in between.
 *
 * A subscriber that has caught up is not read for again through the records of other topics written
 * since. Every record of its topic wakes it, through notify_record_appended(), so when one does, every
 * record written since it caught up is of other topics, and reading starts at the new record itself.
 * The publisher knows where that record starts when it has been told of every record written to the
 * WAL, in order: the record then starts where the last one it was told of ended, and the WAL's count
 * of records has risen by exactly one. A subscriber reads on from where it stopped, through every record
 * since, when a record of its topic may have gone by without waking it: while the publisher did not
 * lead, while the subscriber had no data connection, or when records were written that the publisher
 * was not told of. The owning thread therefore tells the publisher of every record it writes, as soon as
 * it has written it.
 *
 * What each WAL entry holds is described in WalEntryContents.hpp, which reads it. What the
 * entry's own bytes are is the application's business: by default they are the message
 * itself, and the record names no member's session. An application whose entries hold more,
 * such as the matching engine publisher, whose entries are the sequencer's envelopes, gives a
 * RecordReader that finds the message and who it concerns.
 *
 * Not thread-safe: all calls must come from the owning ApplicationThread.
 */
class TopicPublisher {
  public:
    // Returns true if a pdu id belongs to this publisher's topic.
    using MembershipPredicate = std::function<bool(int16_t pdu_id)>;

    /**
     * Reads the message and who it concerns from a WAL entry of this topic. Returns false if the entry
     * cannot be read, and the record is then not sent.
     */
    using RecordReader = std::function<bool(const WalEntryContents& entry, PublishedRecordContents& contents)>;

    // A page batches at most this many records (also bounded by max_batch_payload_bytes).
    static constexpr size_t default_max_records_per_page = 256;
    // ...and at most this many payload bytes, kept well under the 64 KiB outbound slab /
    // decode arena so a batched page can never overflow either.
    static constexpr size_t max_batch_payload_bytes = 32UL * 1024UL;
    // How many WAL records, of any topic, are read for one subscriber before the owning thread
    // gets the chance to handle its other events. Reading this many takes a few milliseconds at most.
    static constexpr int max_records_read_per_turn = 4096;

    // wal is the one the records are written to. It must outlive the publisher, and be open before the
    // first subscription arrives; it need not be open yet when the publisher is made.
    // max_lag_records is the per-topic retention window (F3/R3 policy): the publisher
    // serves at most this many records behind the WAL head, and a subscriber whose ack
    // cursor falls out of the window is dropped with a TopicLagged. 0 disables the
    // policy (unbounded retention; no subscriber is ever dropped for lag).
    // max_records_per_page caps how many records a single TopicPage carries (1 means
    // one record for each time the connection can be written to).
    // read_record reads each entry's message and who it concerns; when none is given, the
    // entry's bytes are the message, and the record names no member's session.
    TopicPublisher(TopicPublisherHost& host, std::string topic_name, MembershipPredicate is_member, const Wal& wal, int64_t max_lag_records = 0,
                   size_t max_records_per_page = default_max_records_per_page, RecordReader read_record = nullptr)
        : host_(host)
        , topic_name_(std::move(topic_name))
        , is_member_(std::move(is_member))
        , read_record_(read_record ? std::move(read_record) : RecordReader(read_entry_as_message))
        , wal_(wal)
        , max_lag_records_(max_lag_records)
        , max_records_per_page_(max_records_per_page == 0 ? 1 : max_records_per_page) {}

    /// The default RecordReader: the entry's bytes are the message, and the record names no member's session.
    static bool read_entry_as_message(const WalEntryContents& entry, PublishedRecordContents& contents) {
        contents = PublishedRecordContents{};
        contents.payload = entry.bytes;
        contents.payload_size = entry.size;
        return true;
    }

    /**
     * @brief Says whether this publisher leads. On becoming the leader it answers, in the order they arrived, the
     *        subscriptions it refused while it did not lead and whose connections are still open, so that a subscriber
     *        waiting on it is served at once, with no new connection (docs/bug_list.md, BUG-0268).
     */
    void set_leader(bool is_leader) {
        const bool becomes_leader = is_leader && !is_leader_;
        is_leader_ = is_leader;
        if (!becomes_leader) {
            return;
        }
        std::vector<WaitingSubscription> waiting;
        waiting.swap(waiting_for_leadership_);
        for (const WaitingSubscription& subscription : waiting) {
            answer_subscription(subscription.connection_id, subscription.topic_name, subscription.subscriber_id, subscription.role, subscription.from_seq_no);
        }
    }

    /// Number of logical subscribers (correlated data+control pairs, keyed by id).
    [[nodiscard]] size_t subscriber_count() const {
        return subscribers_.size();
    }

    /// Tear down every logical subscriber (disconnecting both connections of each) and
    /// forget all subscriber state. Used on loss of leadership so subscribers reconnect
    /// and rediscover the new leader. The WAL head and topic identity are unaffected.
    void drop_all_subscribers() {
        for (auto& entry : subscribers_) {
            const ConnectionID data_connection_id = entry.second.data_connection_id;
            const ConnectionID control_connection_id = entry.second.control_connection_id;
            if (data_connection_id.is_valid()) {
                host_.topic_disconnect(data_connection_id);
            }
            if (control_connection_id.is_valid()) {
                host_.topic_disconnect(control_connection_id);
            }
        }
        subscribers_.clear();
        connection_to_subscriber_id_.clear();
        registry_ = ExternalWalSubscriberRegistry{};
        last_truncation_floor_ = 0;
    }

    /**
     * @brief Handle a TopicSubscribeRequest on the data or control channel.
     *
     * A publisher that does not lead replies TopicNotLeader and keeps both the connection and the request: when it becomes
     * the leader it answers the request as if it had just arrived (set_leader()). A subscriber connected to both
     * publishers of a pair therefore waits on each, with no connection opened or closed while the publishers keep their
     * roles (docs/bug_list.md, BUG-0268). A request for a different topic is rejected by disconnect.
     */
    void on_subscribe_request(ConnectionID connection_id, const pubsub_itc_fw::TopicSubscribeRequestView& view) {
        if (!is_leader_) {
            pubsub_itc_fw::TopicNotLeader not_leader{};
            not_leader.publisher_role = pubsub_itc_fw::TopicPublisherRole::Follower;
            host_.topic_send_not_leader(connection_id, not_leader);
            forget_waiting(connection_id);
            waiting_for_leadership_.push_back(
                WaitingSubscription{connection_id, std::string(view.topic_name), std::string(view.subscriber_id), view.role, view.from_seq_no});
            return;
        }
        answer_subscription(connection_id, std::string(view.topic_name), std::string(view.subscriber_id), view.role, view.from_seq_no);
    }

    /**
     * @brief Which subscriber uses a connection.
     *
     * A host that serves several topics can use this to find out who sent an acknowledgement, for example to measure how far
     * behind one particular subscriber is.
     *
     * @param[in] connection_id A connection, either the data connection or the control connection of a subscriber.
     * @return The subscriber id that subscriber gave when it subscribed, or nothing if no subscriber of this topic uses the
     *         connection.
     */
    [[nodiscard]] std::optional<std::string> subscriber_using(ConnectionID connection_id) const {
        const auto found = connection_to_subscriber_id_.find(connection_id);
        if (found == connection_to_subscriber_id_.end()) {
            return std::nullopt;
        }
        return found->second;
    }

    /**
     * @param[in] wanted Says whether a subscriber id is one of those being looked for.
     * @return Whether any subscriber that is subscribed to this topic now has an id that @p wanted accepts.
     */
    [[nodiscard]] bool has_subscriber(const std::function<bool(std::string_view)>& wanted) const {
        return std::any_of(subscribers_.begin(), subscribers_.end(), [&wanted](const auto& entry) { return wanted(entry.first); });
    }

    /// Advance a subscriber's ack cursor (for WAL truncation + lag) on TopicAck (data channel).
    /// A no-op for a connection this publisher does not own, so a host serving several
    /// publishers (e.g. the MEP, one publisher per topic over a shared WAL) may fan an ack
    /// to all of them and let the owning one act.
    void on_ack(ConnectionID connection_id, const pubsub_itc_fw::TopicAckView& view) {
        auto connection_iterator = connection_to_subscriber_id_.find(connection_id);
        if (connection_iterator == connection_to_subscriber_id_.end()) {
            return;
        }
        registry_.update_cursor(connection_id, view.last_seq_no);
        auto sub_it = subscribers_.find(connection_iterator->second);
        if (sub_it != subscribers_.end()) {
            sub_it->second.acked_cursor = view.last_seq_no;
        }

        // The ack is a truncation cursor (F2): once every subscriber has consumed past a
        // seq_no, the publisher can reclaim the WAL below it. Truncate only when the
        // safe floor actually advances.
        const int64_t safe_floor = registry_.min_cursor();
        if (safe_floor != ExternalWalSubscriberRegistry::no_constraint && safe_floor > last_truncation_floor_) {
            last_truncation_floor_ = safe_floor;
            host_.topic_truncate_wal(safe_floor);
        }
    }

    /// Connection lost: tear down the whole logical subscriber (disconnect the pair).
    void on_connection_lost(ConnectionID connection_id) {
        forget_waiting(connection_id);
        auto connection_iterator = connection_to_subscriber_id_.find(connection_id);
        if (connection_iterator == connection_to_subscriber_id_.end()) {
            return;
        }
        const std::string subscriber_id = connection_iterator->second;
        auto sub_it = subscribers_.find(subscriber_id);
        if (sub_it == subscribers_.end()) {
            connection_to_subscriber_id_.erase(connection_iterator);
            return;
        }

        const ConnectionID data_connection_id = sub_it->second.data_connection_id;
        const ConnectionID control_connection_id = sub_it->second.control_connection_id;
        ConnectionID paired;
        if (connection_id == data_connection_id) {
            paired = control_connection_id;
        } else if (connection_id == control_connection_id) {
            paired = data_connection_id;
        }

        subscribers_.erase(sub_it);
        connection_to_subscriber_id_.erase(data_connection_id);
        connection_to_subscriber_id_.erase(control_connection_id);
        registry_.remove_subscriber(data_connection_id);

        if (paired.is_valid() && paired != connection_id) {
            host_.topic_disconnect(paired);
        }
    }

    /// The socket can accept another frame: stream the subscriber's next record.
    void on_connection_writable(ConnectionID connection_id) {
        auto connection_iterator = connection_to_subscriber_id_.find(connection_id);
        if (connection_iterator == connection_to_subscriber_id_.end()) {
            return;
        }
        auto sub_it = subscribers_.find(connection_iterator->second);
        if (sub_it != subscribers_.end() && connection_id == sub_it->second.data_connection_id) {
            pump_data(connection_iterator->second);
        }
    }

    /**
     * @brief The newest record already in the WAL when the publisher started, @p seq_no, so that what it tells its
     *        subscribers is the newest record covers the records it recovered, and not only those appended since.
     */
    void note_recovered_head(int64_t seq_no) {
        if (seq_no > head_seq_no_) {
            head_seq_no_ = seq_no;
        }
    }

    /**
     * @brief A record was appended to the WAL: advance the head, wake idle subscribers,
     *        and drop any subscriber that has fallen out of the retention window.
     *
     * The record must already be in the WAL. seq_no is the record's (authoritative)
     * sequence number, tracked as the WAL head for the lag policy.
     */
    void notify_record_appended(int64_t seq_no, int16_t pdu_id) {
        if (seq_no > head_seq_no_) {
            head_seq_no_ = seq_no;
        }

        // Where this record starts is known only when it is the one record written since the last the publisher was told of.
        const bool start_known = told_of_a_record_ && wal_.record_count() == record_count_when_last_told_ + 1;
        const WalPosition record_start = end_of_last_record_told_of_;
        told_of_a_record_ = true;
        record_count_when_last_told_ = wal_.record_count();
        end_of_last_record_told_of_ = wal_.write_position();
        if (!start_known) {
            note_that_every_subscriber_may_have_missed_a_record();
        }

        if (!is_member_(pdu_id)) {
            return;
        }
        if (!is_leader_) {
            note_that_every_subscriber_may_have_missed_a_record();
            return;
        }

        // Wake idle subscribers so their cursor streams the new record. One that cannot have missed a record of its topic
        // starts reading at this one.
        for (auto& entry : subscribers_) {
            SubscriberStream* stream = entry.second.stream.get();
            if (stream == nullptr || !stream->idle) {
                continue;
            }
            if (!entry.second.data_connection_id.is_valid()) {
                stream->may_have_missed_a_record = true;
                continue;
            }
            if (start_known && !stream->may_have_missed_a_record && is_before(stream->cursor.position(), record_start)) {
                stream->cursor.open(wal_.directory(), record_start);
            }
            pump_data(entry.first);
        }

        // Drop subscribers whose ack cursor has fallen out of the retention window.
        if (max_lag_records_ <= 0) {
            return;
        }
        const int64_t oldest_retained = oldest_retained_seq_no();
        std::vector<std::string> lagged_out;
        for (const auto& entry : subscribers_) {
            if (entry.second.stream && entry.second.acked_cursor < oldest_retained) {
                lagged_out.push_back(entry.first);
            }
        }
        for (const std::string& subscriber_id : lagged_out) {
            notify_lagged(subscriber_id, "subscriber too far behind the retention window", oldest_retained);
            tear_down(subscriber_id);
        }
    }

    /**
     * @brief Best-effort: send a TopicLagged on a subscriber's control channel.
     *
     * No-op if the subscriber is unknown or has no control channel. Used by the
     * slow-consumer policy (step 4) to notify a lagging subscriber out-of-band.
     */
    void notify_lagged(const std::string& subscriber_id, const std::string& reason, int64_t oldest_retained_seq_no) {
        auto sub_it = subscribers_.find(subscriber_id);
        if (sub_it == subscribers_.end() || !sub_it->second.control_connection_id.is_valid()) {
            return;
        }
        pubsub_itc_fw::TopicLagged lagged{};
        lagged.reason = reason;
        lagged.oldest_retained_seq_no = oldest_retained_seq_no;
        host_.topic_send_lagged(sub_it->second.control_connection_id, lagged);
    }

  private:
    struct SubscriberStream {
        WalCursor cursor;
        int64_t from_seq_no = 0; // records with record_id <= this are skipped
        bool idle = true;        // true == caught up to the WAL head, waiting for a wakeup
        // Whether a record of the topic may have been written since the subscriber last caught up without waking it, so that
        // reading must go on from where it stopped. Cleared each time it catches up.
        bool may_have_missed_a_record = true;
    };

    struct LogicalSubscriber {
        ConnectionID data_connection_id;
        ConnectionID control_connection_id;
        std::unique_ptr<SubscriberStream> stream; // present once the data channel has subscribed
        int64_t acked_cursor = 0;                 // last seq_no the subscriber acked; drives the lag policy
    };

    void note_that_every_subscriber_may_have_missed_a_record() {
        for (auto& entry : subscribers_) {
            if (entry.second.stream) {
                entry.second.stream->may_have_missed_a_record = true;
            }
        }
    }

    void handle_data_subscribe(ConnectionID connection_id, const std::string& subscriber_id, int64_t from_seq_no) {
        LogicalSubscriber& subscriber = subscribers_[subscriber_id];

        // Pre-empt a stale data connection for this subscriber id (reconnect).
        if (subscriber.data_connection_id.is_valid() && subscriber.data_connection_id != connection_id) {
            const ConnectionID stale = subscriber.data_connection_id;
            connection_to_subscriber_id_.erase(stale);
            registry_.remove_subscriber(stale);
            host_.topic_disconnect(stale);
        }

        // Gap-on-resubscribe: a request for a cursor older than the oldest retained
        // record is clamped forward. accepted_from_seq_no > requested tells the
        // subscriber it has a gap and where the stream now starts (F3, the reliable signal).
        const int64_t effective_from = std::max(from_seq_no, oldest_retained_seq_no());

        subscriber.data_connection_id = connection_id;
        subscriber.acked_cursor = effective_from;
        connection_to_subscriber_id_[connection_id] = subscriber_id;
        registry_.register_subscriber(connection_id, subscriber_id, effective_from);

        subscriber.stream = std::make_unique<SubscriberStream>();
        subscriber.stream->from_seq_no = effective_from;
        subscriber.stream->cursor.open(wal_.directory(), wal_.scan_start_for(effective_from + 1));

        // NB: the "-1 == from head" convention is deferred; the tests use a concrete cursor.
        pubsub_itc_fw::TopicSubscribeAck ack{};
        ack.accepted_from_seq_no = effective_from;
        ack.newest_seq_no = head_seq_no_;
        host_.topic_send_subscribe_ack(connection_id, ack);

        pump_data(subscriber_id); // send the first record (if any) and arm
    }

    void handle_control_subscribe(ConnectionID connection_id, const std::string& subscriber_id) {
        LogicalSubscriber& subscriber = subscribers_[subscriber_id];

        if (subscriber.control_connection_id.is_valid() && subscriber.control_connection_id != connection_id) {
            const ConnectionID stale = subscriber.control_connection_id;
            connection_to_subscriber_id_.erase(stale);
            host_.topic_disconnect(stale);
        }

        subscriber.control_connection_id = connection_id;
        connection_to_subscriber_id_[connection_id] = subscriber_id;
        // The control channel neither acks nor streams; it just carries out-of-band signals.
    }

    // The oldest seq_no the publisher will still serve: head - retention window.
    // 0 (serve everything) when the policy is disabled or the head is within the window.
    [[nodiscard]] int64_t oldest_retained_seq_no() const {
        return (max_lag_records_ > 0 && head_seq_no_ > max_lag_records_) ? (head_seq_no_ - max_lag_records_) : 0;
    }

    // Tear down a whole logical subscriber, disconnecting both of its connections.
    void tear_down(const std::string& subscriber_id) {
        auto it = subscribers_.find(subscriber_id);
        if (it == subscribers_.end()) {
            return;
        }
        const ConnectionID data_connection_id = it->second.data_connection_id;
        const ConnectionID control_connection_id = it->second.control_connection_id;
        subscribers_.erase(it);
        connection_to_subscriber_id_.erase(data_connection_id);
        connection_to_subscriber_id_.erase(control_connection_id);
        registry_.remove_subscriber(data_connection_id);
        if (data_connection_id.is_valid()) {
            host_.topic_disconnect(data_connection_id);
        }
        if (control_connection_id.is_valid()) {
            host_.topic_disconnect(control_connection_id);
        }
    }

    // Stream one TopicPage -- a batch of up to max_records_per_page_ records (also
    // bounded by max_batch_payload_bytes) -- on a subscriber's data channel and re-arm
    // its writable notification; or mark it idle if it has caught up to the WAL head.
    // One page per writable keeps delivery socket-paced while amortising the epoll
    // round-trip over the whole batch. Payloads are copied into a reused scratch buffer
    // so they stay valid regardless of the cursor's WAL segment mapping.
    // After max_records_read_per_turn WAL records it stops, sending whatever it has found; with
    // nothing found it sends nothing, and carries on when the connection can next be written to.
    void pump_data(const std::string& subscriber_id) {
        auto it = subscribers_.find(subscriber_id);
        if (it == subscribers_.end() || !it->second.stream || !it->second.data_connection_id.is_valid()) {
            return;
        }
        SubscriberStream& stream = *it->second.stream;
        const ConnectionID data_connection_id = it->second.data_connection_id;

        batch_scratch_.clear();
        batch_records_.clear();
        batch_offsets_.clear();
        batch_comp_id_offsets_.clear();
        batch_comp_id_sizes_.clear();

        // Everything before this position is completely written, because this thread writes the WAL.
        const WalPosition written = wal_.write_position();
        int64_t record_id = 0;
        const uint8_t* data = nullptr;
        size_t size = 0;
        int64_t last_batched_seq_no = 0;
        int records_read = 0;
        bool caught_up = false;
        while (records_read < max_records_read_per_turn) {
            if (!is_before(stream.cursor.position(), written)) {
                caught_up = true;
                break;
            }
            if (!stream.cursor.read_next(record_id, data, size)) {
                // Not expected: every entry before the write position is complete, and the segments that hold them exist. The
                // subscriber is taken to have caught up, and the next record written is looked for again.
                caught_up = true;
                break;
            }
            ++records_read;

            const std::optional<WalEntryContents> contents = read_wal_entry_contents(data, size);
            if (!contents.has_value()) {
                continue; // malformed record; skip
            }
            const int64_t wall_time_ns = contents->wall_time_ns;
            const int16_t pdu_id = contents->pdu_id;
            if (record_id <= stream.from_seq_no || !is_member_(pdu_id)) {
                continue; // already past, or not this topic; skip
            }

            PublishedRecordContents published{};
            if (!read_record_(*contents, published)) {
                continue; // the entry cannot be read; skip
            }

            // The message and the comp id are copied into the scratch buffer, because the cursor's entry is not kept.
            const size_t offset = batch_scratch_.size();
            batch_scratch_.insert(batch_scratch_.end(), published.payload, published.payload + published.payload_size);
            batch_offsets_.push_back(offset);
            const size_t comp_id_offset = batch_scratch_.size();
            batch_scratch_.insert(batch_scratch_.end(), published.sender_comp_id.begin(), published.sender_comp_id.end());
            batch_comp_id_offsets_.push_back(comp_id_offset);

            pubsub_itc_fw::TopicRecord record{};
            record.seq_no = record_id;
            record.pdu_id = pdu_id;
            record.wall_time_ns = wall_time_ns;
            record.payload.data = nullptr; // fixed up below, once the scratch buffer is final
            record.payload.size = published.payload_size;
            record.has_sender_comp_id = !published.sender_comp_id.empty();
            record.sender_comp_id = std::string_view{}; // fixed up below, as the message is
            record.has_origin_gateway_id = published.has_origin_gateway_id;
            record.origin_gateway_id = published.origin_gateway_id;
            record.poss_resend = published.poss_resend;
            batch_records_.push_back(record);
            batch_comp_id_sizes_.push_back(published.sender_comp_id.size());
            last_batched_seq_no = record_id;

            // The cursor is now positioned at the next unread record, so stopping here
            // resumes cleanly on the next writable.
            if (batch_records_.size() >= max_records_per_page_ || batch_scratch_.size() >= max_batch_payload_bytes) {
                break;
            }
        }

        if (caught_up) {
            stream.may_have_missed_a_record = false;
        }
        if (batch_records_.empty()) {
            stream.idle = caught_up;
            if (!caught_up) {
                host_.topic_request_writable_notification(data_connection_id);
            }
            return;
        }

        // The scratch buffer will not move again: point each record at its bytes.
        for (size_t i = 0; i < batch_records_.size(); ++i) {
            batch_records_[i].payload.data = batch_scratch_.data() + batch_offsets_[i];
            if (batch_records_[i].has_sender_comp_id) {
                batch_records_[i].sender_comp_id =
                    std::string_view(reinterpret_cast<const char*>(batch_scratch_.data() + batch_comp_id_offsets_[i]), batch_comp_id_sizes_[i]);
            }
        }

        pubsub_itc_fw::TopicPage page{};
        page.record_count = static_cast<int16_t>(batch_records_.size());
        page.page_number = 1;
        page.total_pages = 1;
        // The head is the newest record recovered at startup or appended since, if the host told this publisher of
        // both; a host that told it of neither leaves the records read as the newest known.
        page.newest_seq_no = head_seq_no_ > last_batched_seq_no ? head_seq_no_ : last_batched_seq_no;
        page.records.data = batch_records_.data();
        page.records.size = batch_records_.size();

        host_.topic_send_page(data_connection_id, last_batched_seq_no, page);
        host_.topic_request_writable_notification(data_connection_id);
        stream.idle = false;
    }

    TopicPublisherHost& host_;
    std::string topic_name_;
    MembershipPredicate is_member_;
    RecordReader read_record_;
    const Wal& wal_;
    int64_t max_lag_records_ = 0;                                // retention window; 0 disables the lag policy
    size_t max_records_per_page_ = default_max_records_per_page; // batch cap per TopicPage
    int64_t head_seq_no_ = 0;                                    // highest seq_no appended to the WAL
    int64_t last_truncation_floor_ = 0;                          // highest safe floor already truncated to
    // A subscription refused while this publisher did not lead, kept so that it can be answered when it leads.
    struct WaitingSubscription {
        ConnectionID connection_id;
        std::string topic_name;
        std::string subscriber_id;
        pubsub_itc_fw::TopicChannelRole role;
        int64_t from_seq_no;
    };
    std::vector<WaitingSubscription> waiting_for_leadership_;

    void forget_waiting(ConnectionID connection_id) {
        waiting_for_leadership_.erase(std::remove_if(waiting_for_leadership_.begin(), waiting_for_leadership_.end(),
                                                     [connection_id](const WaitingSubscription& waiting) { return waiting.connection_id == connection_id; }),
                                      waiting_for_leadership_.end());
    }

    // Answers a subscription while this publisher leads: one for another topic is rejected by disconnect.
    void answer_subscription(ConnectionID connection_id, const std::string& topic_name, const std::string& subscriber_id, pubsub_itc_fw::TopicChannelRole role,
                             int64_t from_seq_no) {
        if (topic_name != topic_name_) {
            host_.topic_disconnect(connection_id);
            return;
        }
        if (role == pubsub_itc_fw::TopicChannelRole::Control) {
            handle_control_subscribe(connection_id, subscriber_id);
        } else {
            handle_data_subscribe(connection_id, subscriber_id, from_seq_no);
        }
    }

    bool is_leader_ = true;
    // What the WAL held when the publisher was last told of a record, by which it knows where the next record starts.
    bool told_of_a_record_ = false;
    size_t record_count_when_last_told_ = 0;
    WalPosition end_of_last_record_told_of_{};
    std::vector<uint8_t> batch_scratch_;                    // reused per-page payload copy buffer
    std::vector<pubsub_itc_fw::TopicRecord> batch_records_; // reused per-page record list
    std::vector<size_t> batch_offsets_;                     // payload offsets into batch_scratch_
    std::vector<size_t> batch_comp_id_offsets_;             // comp id offsets into batch_scratch_
    std::vector<size_t> batch_comp_id_sizes_;               // comp id lengths
    ExternalWalSubscriberRegistry registry_;
    std::unordered_map<std::string, LogicalSubscriber> subscribers_;            // subscriber_id -> pair + stream
    std::unordered_map<ConnectionID, std::string> connection_to_subscriber_id_; // either connection -> subscriber_id
};

} // namespaces
