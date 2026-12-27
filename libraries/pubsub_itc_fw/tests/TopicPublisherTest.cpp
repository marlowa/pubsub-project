// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <ios>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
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
        publisher_.emplace(host_, topic_name, [](int16_t pdu_id) { return pdu_id == topic_record_type; }, *wal_);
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
            wal().append(last_seq_no_, record_type, payload.data(), static_cast<int>(payload.size()), last_seq_no_, 1);
        }
    }

    // Appends records and tells the publisher of each as it is written, as the thread that owns the publisher does.
    void append_and_tell(int count, int16_t record_type) {
        for (int i = 0; i < count; ++i) {
            append(1, record_type);
            publisher().notify_record_appended(last_seq_no_, record_type);
        }
    }

    void subscribe(int64_t from_seq_no) {
        TopicSubscribeRequestView request{};
        request.topic_name = topic_name;
        request.subscriber_id = "subscriber";
        request.role = TopicChannelRole::Data;
        request.from_seq_no = from_seq_no;
        publisher().on_subscribe_request(connection_, request);
    }

    // Every record these tests append has the same size, so the first entry ends a third of the way through three.
    void copy_first_entry_to_the_write_position() {
        const WalPosition end = wal().write_position();
        ASSERT_EQ(end.segment, 0U);
        ASSERT_EQ(last_seq_no_, 3);
        std::vector<char> entry(end.offset / 3);
        std::fstream file(directory_ + "/wal_000000.log", std::ios::in | std::ios::out | std::ios::binary);
        file.read(entry.data(), static_cast<std::streamsize>(entry.size()));
        file.seekp(static_cast<std::streamoff>(end.offset));
        file.write(entry.data(), static_cast<std::streamsize>(entry.size()));
        ASSERT_TRUE(file.good());
    }

    void change_a_byte_of_the_first_segment(uint64_t offset) {
        std::fstream file(directory_ + "/wal_000000.log", std::ios::in | std::ios::out | std::ios::binary);
        file.seekg(static_cast<std::streamoff>(offset));
        const int byte = file.get();
        file.seekp(static_cast<std::streamoff>(offset));
        file.put(static_cast<char>(byte ^ 0xff));
        ASSERT_TRUE(file.good());
    }

    // Tells the publisher its connection can be written to, as the reactor does once each time it is asked.
    void tell_writable() {
        ++writable_notifications_given_;
        publisher().on_connection_writable(connection_);
    }

    // Tells the publisher its connection can be written to, once for each time it has asked to be told and not yet been, until it
    // stops asking. Returns how many times that was. Gives up, failing the test, if the publisher never stops asking.
    int write_until_caught_up() {
        int turns = 0;
        while (host_.writable_notifications_requested > writable_notifications_given_) {
            if (turns == 1000) {
                ADD_FAILURE() << "the publisher is still asking to be told after " << turns << " turns";
                break;
            }
            ++turns;
            tell_writable();
        }
        return turns;
    }

    std::string directory_;
    std::optional<Wal> wal_;
    int64_t last_seq_no_{0};
    RecordingHost host_;
    std::optional<TopicPublisher> publisher_;
    // The WAL and the publisher, which SetUp makes; a test that reaches either without it is broken.
    [[nodiscard]] Wal& wal() {
        if (!wal_.has_value()) {
            throw std::runtime_error("TopicPublisherTest: the WAL has not been made");
        }
        return *wal_;
    }
    [[nodiscard]] const Wal& wal() const {
        if (!wal_.has_value()) {
            throw std::runtime_error("TopicPublisherTest: the WAL has not been made");
        }
        return *wal_;
    }
    [[nodiscard]] TopicPublisher& publisher() {
        if (!publisher_.has_value()) {
            throw std::runtime_error("TopicPublisherTest: the publisher has not been made");
        }
        return *publisher_;
    }
    [[nodiscard]] const TopicPublisher& publisher() const {
        if (!publisher_.has_value()) {
            throw std::runtime_error("TopicPublisherTest: the publisher has not been made");
        }
        return *publisher_;
    }
    // How many times the tests have told the publisher its connection can be written to.
    int writable_notifications_given_{0};
    const ConnectionID connection_{1};
};

} // un-named namespace

TEST_F(TopicPublisherTest, ReadsABoundedNumberOfRecordsInEachTurnWhenTheTopicHasFew) {
    append(3 * TopicPublisher::max_records_read_per_turn, other_record_type);
    append(1, topic_record_type);

    subscribe(0);
    EXPECT_TRUE(host_.seq_nos_sent.empty()) << "the topic's only record is far beyond what one turn may read";
    EXPECT_EQ(host_.writable_notifications_requested, 1);

    tell_writable();
    tell_writable();
    EXPECT_TRUE(host_.seq_nos_sent.empty());
    EXPECT_EQ(host_.writable_notifications_requested, 3);

    tell_writable();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_});
}

TEST_F(TopicPublisherTest, ARecordAppendedWhileTheWalIsStillBeingReadIsSentOnceAndInItsTurn) {
    append(2 * TopicPublisher::max_records_read_per_turn, other_record_type);
    subscribe(0);

    append(1, topic_record_type);
    publisher().notify_record_appended(last_seq_no_, topic_record_type);
    EXPECT_TRUE(host_.seq_nos_sent.empty()) << "being told of a record must not start another read while one is under way";
    EXPECT_EQ(host_.writable_notifications_requested, 1);

    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_});
}

// The records of other topics are written without the publisher being told of them, so it does not know where the new record starts.
TEST_F(TopicPublisherTest, ASubscriberIsReadForInBoundedTurnsThroughRecordsThePublisherWasNotToldOf) {
    append(1, topic_record_type);
    subscribe(0);
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{1});

    const int requested_before = host_.writable_notifications_requested;
    append(2 * TopicPublisher::max_records_read_per_turn, other_record_type);
    append(1, topic_record_type);
    publisher().notify_record_appended(last_seq_no_, topic_record_type);
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{1});
    EXPECT_EQ(host_.writable_notifications_requested, requested_before + 1);

    tell_writable();
    tell_writable();
    EXPECT_EQ(host_.seq_nos_sent, (std::vector<int64_t>{1, last_seq_no_}));
}

TEST_F(TopicPublisherTest, ASubscriberThatHasCaughtUpIsSentTheNextRecordOfItsTopicAtOnceAfterManyRecordsOfOtherTopics) {
    append_and_tell(1, topic_record_type);
    subscribe(0);
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{1});

    append_and_tell(2 * TopicPublisher::max_records_read_per_turn, other_record_type);
    append_and_tell(1, topic_record_type);
    EXPECT_EQ(host_.seq_nos_sent, (std::vector<int64_t>{1, last_seq_no_})) << "the new record is sent in the turn it wakes the subscriber";
    EXPECT_EQ(write_until_caught_up(), 1);
}

TEST_F(TopicPublisherTest, ARecordOfTheTopicWrittenWhileThePublisherDidNotLeadIsStillSent) {
    append_and_tell(1, topic_record_type);
    subscribe(0);
    write_until_caught_up();

    publisher().set_leader(false);
    append_and_tell(10, other_record_type);
    append_and_tell(1, topic_record_type);
    const int64_t written_while_not_leading = last_seq_no_;
    publisher().set_leader(true);
    append_and_tell(10, other_record_type);
    append_and_tell(1, topic_record_type);
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, (std::vector<int64_t>{1, written_while_not_leading, last_seq_no_}));
}

TEST_F(TopicPublisherTest, ARecordOfTheTopicWrittenWithoutThePublisherBeingToldIsStillSent) {
    append_and_tell(1, topic_record_type);
    subscribe(0);
    write_until_caught_up();

    append(1, topic_record_type);
    const int64_t not_told_of = last_seq_no_;
    append_and_tell(10, other_record_type);
    append_and_tell(1, topic_record_type);
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, (std::vector<int64_t>{1, not_told_of, last_seq_no_}));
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

TEST_F(TopicPublisherTest, StartsReadingNearTheRecordAskedFor) {
    append(3 * TopicPublisher::max_records_read_per_turn, topic_record_type);
    const int64_t already_held = last_seq_no_;
    append(1, topic_record_type);

    subscribe(already_held);
    EXPECT_EQ(host_.accepted_from_seq_no, already_held);
    EXPECT_EQ(host_.seq_nos_sent, std::vector<int64_t>{last_seq_no_}) << "the record asked for is reached in the first turn";
}

// A complete entry is put where the next record will be written. The WAL does not hold it as a record, so it is sent only by a
// publisher that reads past the last record written, which is how it would come to read every empty segment as well.
TEST_F(TopicPublisherTest, DoesNotReadPastTheLastRecordWritten) {
    append(3, topic_record_type);
    copy_first_entry_to_the_write_position();

    subscribe(0);
    write_until_caught_up();
    EXPECT_EQ(host_.seq_nos_sent, (std::vector<int64_t>{1, 2, 3}));
}

TEST_F(TopicPublisherTest, CarriesOnInTheNextSegmentAfterCatchingUpAtTheEndOfOne) {
    append(1, topic_record_type);
    subscribe(0);
    std::vector<int64_t> expected{1};
    while (wal().write_position().segment < 3) {
        append(1, topic_record_type);
        publisher().notify_record_appended(last_seq_no_, topic_record_type);
        write_until_caught_up();
        expected.push_back(last_seq_no_);
    }
    EXPECT_EQ(host_.seq_nos_sent, expected);
}

TEST_F(TopicPublisherTest, RefusesToReadPastADamagedRecord) {
    append(5, topic_record_type);
    change_a_byte_of_the_first_segment(2 * (wal().write_position().offset / 5) + 40);

    EXPECT_THROW(subscribe(0), PubSubItcException);
}

} // namespaces
