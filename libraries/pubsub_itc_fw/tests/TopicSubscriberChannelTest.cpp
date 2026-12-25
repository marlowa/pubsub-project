// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file TopicSubscriberChannelTest.cpp
 * @brief Unit tests for what TopicSubscriberChannel asks a publisher for and acknowledges to it.
 *
 * The channel is given encoded pages directly, and its host records what the channel sends.
 */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/TopicAcknowledgeWhen.hpp>
#include <pubsub_itc_fw/TopicSubscriberChannel.hpp>

#include <topics.hpp>

namespace pubsub_itc_fw::tests {

namespace {

constexpr int ack_interval = 4;

const ConnectionID first_connection{1, "publisher"};
const ConnectionID second_connection{2, "publisher"};
const ConnectionID no_connection{};

class RecordingHost : public TopicSubscriberChannelHost {
  public:
    struct SentAcknowledgement {
        int connection;
        int64_t last_seq_no;

        bool operator==(const SentAcknowledgement& other) const {
            return connection == other.connection && last_seq_no == other.last_seq_no;
        }
    };

    void topic_send_subscribe_request([[maybe_unused]] ConnectionID connection_id, const TopicSubscribeRequest& request) override {
        requested_after.push_back(request.from_seq_no);
    }

    void topic_send_ack(ConnectionID connection_id, const TopicAck& ack) override {
        acknowledgements.push_back({connection_id.get_value(), ack.last_seq_no});
    }

    std::vector<int64_t> requested_after;
    std::vector<SentAcknowledgement> acknowledgements;
};

using Sent = std::vector<RecordingHost::SentAcknowledgement>;

} // un-named namespace

class TopicSubscriberChannelTest : public ::testing::Test {
  protected:
    TopicSubscriberChannel make_channel(TopicAcknowledgeWhen acknowledge_when) {
        return TopicSubscriberChannel(
            host_, "subscriber", "orders", 0,
            [this](const TopicRecordView& record) {
                delivered_.push_back(record.seq_no);
                if (while_delivering_) {
                    while_delivering_(record.seq_no);
                }
            },
            ack_interval, acknowledge_when);
    }

    // Gives the channel one page, holding the records first to last.
    static void give_page(TopicSubscriberChannel& channel, int64_t first, int64_t last) {
        const uint8_t byte = 7;
        std::vector<TopicRecord> records;
        for (int64_t seq_no = first; seq_no <= last; ++seq_no) {
            TopicRecord record{};
            record.seq_no = seq_no;
            record.payload.data = &byte;
            record.payload.size = 1;
            records.push_back(record);
        }
        TopicPage page{};
        page.record_count = static_cast<int16_t>(records.size());
        page.newest_seq_no = last;
        page.records.data = records.data();
        page.records.size = records.size();

        std::vector<uint8_t> encoded(64 * 1024);
        size_t bytes_written = 0;
        size_t bytes_needed = 0;
        ASSERT_TRUE(encode(page, encoded.data(), encoded.size(), bytes_written, bytes_needed));
        std::vector<uint8_t> arena_bytes(64 * 1024);
        BumpAllocator arena(arena_bytes.data(), arena_bytes.size());
        channel.on_page_from(first_connection, encoded.data(), bytes_written, arena);
    }

    RecordingHost host_;
    std::vector<int64_t> delivered_;
    std::function<void(int64_t)> while_delivering_;
};

TEST_F(TopicSubscriberChannelTest, RecordsAreAcknowledgedAsTheyAreDeliveredUnlessAskedOtherwise) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Delivered);
    give_page(channel, 1, 3);
    EXPECT_TRUE(host_.acknowledgements.empty());
    give_page(channel, 4, 5);
    EXPECT_EQ(host_.acknowledgements, (Sent{{1, 5}}));
    channel.on_connected(second_connection);
    EXPECT_EQ(host_.requested_after, (std::vector<int64_t>{5}));
}

TEST_F(TopicSubscriberChannelTest, DeliveringRecordsAcknowledgesNothingWhenTheyAreAcknowledgedAsFinished) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    give_page(channel, 1, 100);
    EXPECT_EQ(delivered_.size(), 100U);
    EXPECT_TRUE(host_.acknowledgements.empty());
}

TEST_F(TopicSubscriberChannelTest, ThePublisherIsToldEachIntervalAndWhenEverythingIsFinished) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    give_page(channel, 1, 10);
    for (int64_t seq_no = 1; seq_no <= 10; ++seq_no) {
        channel.finish_through(seq_no, first_connection);
    }
    // Every fourth record, and then the tenth, because nothing delivered is left to finish.
    EXPECT_EQ(host_.acknowledgements, (Sent{{1, 4}, {1, 8}, {1, 10}}));
    channel.finish_through(10, first_connection);
    channel.finish_through(3, first_connection);
    EXPECT_EQ(host_.acknowledgements.size(), 3U) << "a number no higher than the last was acknowledged";
    EXPECT_EQ(channel.last_finished_seq_no(), 10);
}

TEST_F(TopicSubscriberChannelTest, ANewSubscriptionAsksForWhatIsNotFinishedAndDeliversNothingTwice) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    give_page(channel, 1, 10);
    channel.finish_through(6, first_connection);
    channel.on_connected(second_connection);
    EXPECT_EQ(host_.requested_after, (std::vector<int64_t>{6})) << "the publisher takes this as the subscriber's position";
    give_page(channel, 7, 12);
    EXPECT_EQ(delivered_, (std::vector<int64_t>{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12}));
}

TEST_F(TopicSubscriberChannelTest, WhatIsFinishedWithNoPublisherIsToldToTheNextThatServes) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    channel.on_connected(second_connection);
    give_page(channel, 1, 10);
    channel.finish_through(10, no_connection);
    EXPECT_TRUE(host_.acknowledgements.empty());
    // The second publisher becomes the leader and answers the request made at the start, which asked for everything.
    TopicSubscribeAckView accepted{};
    accepted.accepted_from_seq_no = 0;
    channel.on_subscribe_ack_from(second_connection, accepted);
    EXPECT_EQ(host_.acknowledgements, (Sent{{2, 10}}));
}

TEST_F(TopicSubscriberChannelTest, ASubscriptionThatStartsWhereTheSubscriberIsNeedsNoAcknowledgement) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    give_page(channel, 1, 10);
    channel.finish_through(6, no_connection);
    TopicSubscribeAckView accepted{};
    accepted.accepted_from_seq_no = 6;
    channel.on_subscribe_ack_from(second_connection, accepted);
    EXPECT_TRUE(host_.acknowledgements.empty());
}

TEST_F(TopicSubscriberChannelTest, ARecordCanBeFinishedWithWhileItIsBeingDelivered) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    while_delivering_ = [&channel](int64_t seq_no) { channel.finish_through(seq_no, first_connection); };
    give_page(channel, 1, 2);
    EXPECT_EQ(host_.acknowledgements, (Sent{{1, 1}, {1, 2}}));
}

TEST_F(TopicSubscriberChannelTest, FinishingWithARecordNotDeliveredIsRefused) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    give_page(channel, 1, 3);
    EXPECT_THROW(channel.finish_through(4, first_connection), PreconditionAssertion);
    // After a restart, a confirmation for a record of the earlier subscription is refused as well.
    channel.restart_after(1);
    EXPECT_THROW(channel.finish_through(3, first_connection), PreconditionAssertion);
}

TEST_F(TopicSubscriberChannelTest, SayingWhatIsFinishedIsRefusedWhenRecordsAreAcknowledgedAsDelivered) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Delivered);
    give_page(channel, 1, 3);
    EXPECT_THROW(channel.finish_through(2, first_connection), PreconditionAssertion);
}

TEST_F(TopicSubscriberChannelTest, RestartingDeliversRecordsAgainFromThePlaceNamed) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    give_page(channel, 1, 5);
    channel.finish_through(2, first_connection);
    channel.restart_after(2);
    channel.on_connected(second_connection);
    EXPECT_EQ(host_.requested_after, (std::vector<int64_t>{2}));
    give_page(channel, 3, 6);
    EXPECT_EQ(delivered_, (std::vector<int64_t>{1, 2, 3, 4, 5, 3, 4, 5, 6}));
}

TEST_F(TopicSubscriberChannelTest, RestartingWhileARecordIsDeliveredLeavesTheRestOfItsPage) {
    TopicSubscriberChannel channel = make_channel(TopicAcknowledgeWhen::Finished);
    while_delivering_ = [&channel](int64_t seq_no) {
        if (seq_no == 3) {
            channel.restart_after(1);
        }
    };
    give_page(channel, 1, 5);
    EXPECT_EQ(delivered_, (std::vector<int64_t>{1, 2, 3}));
    EXPECT_EQ(channel.last_applied_seq_no(), 1);
    while_delivering_ = nullptr;
    give_page(channel, 2, 4);
    EXPECT_EQ(delivered_, (std::vector<int64_t>{1, 2, 3, 2, 3, 4}));
}

} // namespaces
