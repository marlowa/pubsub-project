// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/Wal.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>

#include <topics.hpp>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

namespace pubsub_itc_fw::tests {

namespace {

constexpr const char* topic_name = "technical_events";
constexpr int16_t topic_record_type = 7;
constexpr int16_t other_record_type = 9;
// Small enough that the records of these tests fill many segments.
constexpr size_t segment_size = 65'536;

// Keeps what the publisher asks for, in place of a thread with real connections.
class RecordingHost : public TopicPublisherHost {
  public:
    void topic_send_subscribe_ack(ConnectionID /*connection_id*/, const TopicSubscribeAck& ack) override {
        accepted_from_seq_no = ack.accepted_from_seq_no;
    }
    void topic_send_page(ConnectionID /*connection_id*/, int64_t /*seq_no*/, const TopicPage& page) override {
        for (size_t i = 0; i < page.records.size; ++i) {
            seq_nos_sent.push_back(page.records.data[i].seq_no);
        }
    }
    void topic_send_not_leader(ConnectionID /*connection_id*/, const TopicNotLeader& /*not_leader*/) override {}
    void topic_send_lagged(ConnectionID /*control_connection_id*/, const TopicLagged& /*lagged*/) override {}
    void topic_disconnect(ConnectionID /*connection_id*/) override {}
    void topic_request_writable_notification(ConnectionID /*connection_id*/) override {
        ++writable_notifications_requested;
    }
    void topic_truncate_wal(int64_t /*safe_seq_no*/) override {}

    std::vector<int64_t> seq_nos_sent;
    int64_t accepted_from_seq_no{-1};
    int writable_notifications_requested{0};
};

class TopicPublisherTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = tests_common::make_scratch_directory("topic_publisher");
        wal_.emplace();
        wal_->open(directory_, segment_size);
        publisher_.emplace(host_, topic_name, [](int16_t pdu_id) { return pdu_id == topic_record_type; }, directory_);
    }

    void TearDown() override {
        // The WAL's helper thread creates the next segment ahead of the writer, so the WAL is shut down, and
        // the thread with it, before its directory is removed.
        publisher_.reset();
        wal_.reset();
        tests_common::remove_scratch_directory(directory_);
    }

    void append(int count, int16_t record_type) {
        const std::vector<uint8_t> payload(32, 0x5a);
        for (int i = 0; i < count; ++i) {
            ++last_seq_no_;
            wal_->append(last_seq_no_, record_type, payload.data(), static_cast<int>(payload.size()), last_seq_no_, 1);
        }
    }

    void subscribe(int64_t from_seq_no) {
        TopicSubscribeRequestView request{};
        request.topic_name = topic_name;
        request.subscriber_id = "subscriber";
        request.role = TopicChannelRole::Data;
        request.from_seq_no = from_seq_no;
        publisher_->on_subscribe_request(connection_, request);
    }

    // Tells the publisher its connection can be written to, once for each time it has asked to be told, until it stops
    // asking. Returns how many times that was. Gives up, failing the test, if the publisher never stops asking.
    int write_until_caught_up() {
        int turns = 0;
        while (host_.writable_notifications_requested > turns) {
            if (turns == 1000) {
                ADD_FAILURE() << "the publisher is still asking to be told after " << turns << " turns";
                break;
            }
            ++turns;
            publisher_->on_connection_writable(connection_);
        }
        return turns;
    }

    std::string directory_;
    std::optional<Wal> wal_;
    int64_t last_seq_no_{0};
    RecordingHost host_;
    std::optional<TopicPublisher> publisher_;
    const ConnectionID connection_{1};
};

} // un-named namespace

TEST_F(TopicPublisherTest, ReadsABoundedNumberOfRecordsInEachTurnWhenTheTopicHasFew) {
    append(3 * TopicPublisher::max_records_read_per_turn, other_record_type);
    append(1, topic_record_type);

    subscribe(0);
    EXPECT_TRUE(host_.seq_nos_sent.empty()) << "the topic's only record is far beyond what one turn may read";
    EXPECT_EQ(host_.writable_notifications_requested, 1);

    publisher_->on_connection_writable(connection_);
    publisher_->on_connection_writable(connection_);
    EXPECT_TRUE(host_.seq_nos_sent.empty());
    EXPECT_EQ(host_.writable_notifications_requested, 3);

    publisher_->on_connection_writable(connection_);
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_});
}

TEST_F(TopicPublisherTest, ARecordAppendedWhileTheWalIsStillBeingReadIsSentOnceAndInItsTurn) {
    append(2 * TopicPublisher::max_records_read_per_turn, other_record_type);
    subscribe(0);

    append(1, topic_record_type);
    publisher_->notify_record_appended(last_seq_no_, topic_record_type);
    EXPECT_TRUE(host_.seq_nos_sent.empty()) << "being told of a record must not start another read while one is under way";
    EXPECT_EQ(host_.writable_notifications_requested, 1);

    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_});
}

TEST_F(TopicPublisherTest, ASubscriberThatHasCaughtUpIsReadForInBoundedTurnsAfterManyRecordsOfOtherTopics) {
    append(1, topic_record_type);
    subscribe(0);
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{1});

    const int requested_before = host_.writable_notifications_requested;
    append(2 * TopicPublisher::max_records_read_per_turn, other_record_type);
    append(1, topic_record_type);
    publisher_->notify_record_appended(last_seq_no_, topic_record_type);
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{1});
    EXPECT_EQ(host_.writable_notifications_requested, requested_before + 1);

    publisher_->on_connection_writable(connection_);
    publisher_->on_connection_writable(connection_);
    EXPECT_EQ(host_.seq_nos_sent, (std::vector<int64_t>{1, last_seq_no_}));
}

TEST_F(TopicPublisherTest, ATurnThatFindsSomeRecordsSendsThemWithoutWaitingForAFullPage) {
    append(1, topic_record_type);
    append(2 * TopicPublisher::max_records_read_per_turn, other_record_type);

    subscribe(0);
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{1});
    EXPECT_EQ(host_.writable_notifications_requested, 1);
}

TEST_F(TopicPublisherTest, StopsAskingToBeToldOnceItHasReadTheWholeWal) {
    append(2 * TopicPublisher::max_records_read_per_turn + 1, other_record_type);
    subscribe(0);

    EXPECT_EQ(write_until_caught_up(), 2);
    EXPECT_TRUE(host_.seq_nos_sent.empty());
}

TEST_F(TopicPublisherTest, StartsReadingNearTheRecordAskedForWhenGivenAReadStartFinder) {
    append(3 * TopicPublisher::max_records_read_per_turn, topic_record_type);
    const int64_t already_held = last_seq_no_;
    append(1, topic_record_type);
    std::vector<int64_t> looked_for;
    publisher_->set_read_start_finder([this, &looked_for](int64_t seq_no) {
        looked_for.push_back(seq_no);
        return wal_->scan_start_for(seq_no);
    });

    subscribe(already_held);
    EXPECT_EQ(looked_for, std::vector<int64_t>{already_held + 1});
    EXPECT_EQ(host_.accepted_from_seq_no, already_held);
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_}) << "the record asked for is reached in the first turn";
}

TEST_F(TopicPublisherTest, ReadsFromTheStartOfTheWalWithoutAReadStartFinder) {
    append(3 * TopicPublisher::max_records_read_per_turn, topic_record_type);
    const int64_t already_held = last_seq_no_;
    append(1, topic_record_type);

    subscribe(already_held);
    EXPECT_TRUE(host_.seq_nos_sent.empty());
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_});
}

} // namespaces
