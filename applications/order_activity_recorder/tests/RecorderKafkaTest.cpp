// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file RecorderKafkaTest.cpp
 * @brief Tests of the recorder's thread with a real publisher, over TCP, and a real Kafka, which the tests disturb.
 *
 * scripts/kafka_recorder_test.py starts Kafka and runs this program. It is not run by the build, which has no Kafka.
 */

// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's kill and sigaction, which <csignal> does not declare
#include <signal.h> // IWYU pragma: keep
#include <stdlib.h> // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's setenv, which <cstdlib> does not declare

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iostream> // IWYU pragma: keep
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <librdkafka/rdkafka.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingProducerInterface.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/KafkaDeleter.hpp>
#include <external_messaging/KafkaMessagePosition.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/ProducerFactory.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <order_activity_recorder_test_events.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/tests_common/ThreadSanitizerBuild.hpp>

#include "DayOfRecords.hpp"
#include "RecorderThread.hpp"
#include "RecorderWithPublisherTest.hpp"

namespace order_activity_recorder {

namespace {

using external_messaging::KafkaMessagePosition;

constexpr int32_t today = DayOfRecords::trading_day;
constexpr int32_t registry_id = 0x0102'0304;

std::string setting(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr) {
        ADD_FAILURE() << name << " is not set. Run this program with scripts/kafka_recorder_test.py";
        return "";
    }
    return value;
}

// Does one thing to Kafka. See control() in scripts/kafka_recorder_test.py.
void tell_kafka(const std::string& command) {
    const std::string full_command = setting("PUBSUB_KAFKA_TEST_CONTROL") + " " + command;
    ASSERT_EQ(std::system(full_command.c_str()), 0) << command; // NOLINT(cert-env33-c) -- runs the test's own Kafka control script
}

#ifdef EXTERNAL_MESSAGING_HAS_KERBEROS
std::atomic<int> child_signals{0};

// Counts the SIGCHLD signals this process receives while it exists. The kernel sends one when a child process ends.
class ChildSignalCounter {
  public:
    ~ChildSignalCounter() {
        ::sigaction(SIGCHLD, &before_, nullptr);
    }

    ChildSignalCounter() {
        child_signals.store(0, std::memory_order_relaxed);
        struct sigaction action {};
        action.sa_handler = [](int) { child_signals.fetch_add(1, std::memory_order_relaxed); };
        action.sa_flags = SA_RESTART;
        EXPECT_EQ(::sigaction(SIGCHLD, &action, &before_), 0);
    }

    ChildSignalCounter(const ChildSignalCounter&) = delete;
    ChildSignalCounter& operator=(const ChildSignalCounter&) = delete;

    static int count() {
        return child_signals.load(std::memory_order_relaxed);
    }

  private:
    struct sigaction before_ {};
};
#endif

struct StoredMessage {
    KafkaMessagePosition position;
    std::string producer_identity;
    std::string key;
    std::vector<uint8_t> payload;
};

// Passes everything on to the Kafka producer, and does something just before a chosen event is published.
class DisturbingProducer : public external_messaging::ExternalMessagingProducerInterface {
  public:
    DisturbingProducer(std::unique_ptr<external_messaging::ExternalMessagingProducerInterface> producer, int64_t disturb_at, std::function<void()> disturb)
        : producer_(std::move(producer)), disturb_at_(disturb_at), disturb_(std::move(disturb)) {}

    std::tuple<external_messaging::PublishOutcome, std::string> publish(const external_messaging::ExternalMessage& message) override {
        if (disturb_ != nullptr && message.seq_no >= disturb_at_) {
            std::exchange(disturb_, nullptr)();
        }
        return producer_->publish(message);
    }

    void request_last_stored_event(external_messaging::DeclaredTopic topic) override {
        producer_->request_last_stored_event(topic);
    }

    int64_t start_producer() override {
        return producer_->start_producer();
    }

    int64_t only_read(external_messaging::DeclaredTopic topic) override {
        return producer_->only_read(topic);
    }

  private:
    std::unique_ptr<external_messaging::ExternalMessagingProducerInterface> producer_;
    int64_t disturb_at_;
    std::function<void()> disturb_;
};

} // un-named namespace

class RecorderKafkaTest : public RecorderWithPublisherTest {
  protected:
    void SetUp() override {
        RecorderWithPublisherTest::SetUp();
        external_messaging::KafkaConnectionConfiguration connection;
        connection.bootstrap_servers = {setting("PUBSUB_KAFKA_TEST_SERVER")};
        // Each test has a topic of its own.
        connection.topic_prefix =
            fmt::format("{}.{}.", ::testing::UnitTest::GetInstance()->current_test_info()->name(), std::chrono::system_clock::now().time_since_epoch().count());
        connection.trusted_certificates_file = setting("PUBSUB_KAFKA_TEST_CERTIFICATES");
        connection.username = setting("PUBSUB_KAFKA_TEST_USERNAME");
        connection.password = setting("PUBSUB_KAFKA_TEST_PASSWORD");
        connection.schemas = {{"OrderEvent", 1, registry_id}};
        messaging_.system = external_messaging::ExternalMessagingSystem::Kafka;
        messaging_.kafka = connection;
        topic_ = connection.topic_prefix + "order_events";
        producer_.retry_delay = std::chrono::milliseconds(200);
        // A test that failed may have left Kafka frozen or dead.
        tell_kafka("start");
    }

    void TearDown() override {
        RecorderWithPublisherTest::TearDown();
        factory_.reset();
    }

    void create_topic() const {
        tell_kafka("create-topic " + topic_);
    }

    void start_recorder() {
        start_recorder_disturbed_at(0, nullptr);
    }

    // `disturb` is called on the recorder's thread, just before the first event numbered `seq_no` or later is published.
    void start_recorder_disturbed_at(int64_t seq_no, const std::function<void()>& disturb) {
        messaging_.producer = producer_;
        start_recorder_with([this, seq_no, &disturb](pubsub_itc_fw::Reactor& reactor) -> RecorderThread::ProducerMaker {
            factory_ = std::make_unique<external_messaging::ProducerFactory>(logger_->logger, reactor, messaging_, pubsub_itc_fw::ThreadID{2});
            return [this, seq_no, disturb](external_messaging::ProducerReportSender sender) {
                return std::make_unique<DisturbingProducer>(factory_->make(sender), seq_no, disturb);
            };
        });
    }

    bool wait_until_everything_is_finished_with(std::chrono::seconds limit = std::chrono::seconds(60)) const {
        return wait_for([this]() { return publisher_->recorder_finished_with.load(std::memory_order_acquire) >= last_record_; }, limit);
    }

    void publish_day(int64_t last_record) {
        last_record_ = last_record;
        start_publisher(last_record);
    }

    // Stores a message as if an earlier run had published it.
    void store_event(int32_t trading_day, int64_t seq_no) const {
        rd_kafka_headers_t* headers = rd_kafka_headers_new(2);
        rd_kafka_header_add(headers, KafkaMessagePosition::trading_day_header, -1, std::to_string(trading_day).c_str(), -1);
        rd_kafka_header_add(headers, KafkaMessagePosition::seq_no_header, -1, std::to_string(seq_no).c_str(), -1);
        store_message(headers);
    }

    // Stores a message with these headers, which librdkafka then owns. The arguments are given as an array, as
    // KafkaProducer gives them, because librdkafka's RD_KAFKA_V_ macros check their types with a GNU extension that
    // Clang refuses.
    void store_message(rd_kafka_headers_t* headers) const {
        const std::unique_ptr<rd_kafka_t, KafkaClientDeleter> client =
            make_client(RD_KAFKA_PRODUCER, external_messaging::make_producer_properties(kafka(), "test"));
        ASSERT_NE(client, nullptr);
        std::array<rd_kafka_vu_t, 2> arguments{};
        arguments[0].vtype = RD_KAFKA_VTYPE_TOPIC;
        arguments[0].u.cstr = topic_.c_str();
        arguments[1].vtype = RD_KAFKA_VTYPE_HEADERS;
        arguments[1].u.headers = headers;
        const std::unique_ptr<rd_kafka_error_t, external_messaging::KafkaDeleter> error(rd_kafka_produceva(client.get(), arguments.data(), arguments.size()));
        if (error != nullptr) {
            // librdkafka takes the headers only when it takes the message.
            rd_kafka_headers_destroy(headers);
            FAIL() << "librdkafka did not take the message: " << rd_kafka_error_string(error.get());
        }
        ASSERT_EQ(rd_kafka_flush(client.get(), 20'000), RD_KAFKA_RESP_ERR_NO_ERROR);
    }

    // Everything on the topic, read as a consumer does.
    std::vector<StoredMessage> stored() const {
        std::vector<StoredMessage> messages;
        const external_messaging::KafkaProperties properties = external_messaging::make_reader_properties(kafka(), "test");
        const std::unique_ptr<rd_kafka_t, KafkaClientDeleter> client = make_client(RD_KAFKA_CONSUMER, properties);
        EXPECT_NE(client, nullptr);
        rd_kafka_topic_t* topic = rd_kafka_topic_new(client.get(), topic_.c_str(), nullptr);
        EXPECT_EQ(rd_kafka_consume_start(topic, 0, RD_KAFKA_OFFSET_BEGINNING), 0);
        bool finished = false;
        while (!finished) {
            rd_kafka_message_t* message = rd_kafka_consume(topic, 0, 20'000);
            if (message == nullptr) {
                ADD_FAILURE() << "Kafka sent nothing for 20 seconds";
                break;
            }
            if (message->err == RD_KAFKA_RESP_ERR__PARTITION_EOF) {
                finished = true;
            } else if (message->err != RD_KAFKA_RESP_ERR_NO_ERROR) {
                ADD_FAILURE() << rd_kafka_message_errstr(message);
                finished = true;
            } else {
                messages.push_back(copy_of(*message));
            }
            rd_kafka_message_destroy(message);
        }
        rd_kafka_consume_stop(topic, 0);
        rd_kafka_topic_destroy(topic);
        return messages;
    }

    // Does what a consumer does, which is to discard an event no later than the last, and checks that what is left is every event
    // there should be, in order. Checks too that every repeat is identical to the first copy. Returns how many repeats there are.
    size_t expect_every_event_once_repeats_are_discarded() const {
        const std::vector<StoredMessage> messages = stored();
        std::vector<int64_t> kept;
        std::map<int64_t, const StoredMessage*> first_copies;
        size_t repeats = 0;
        for (const StoredMessage& message : messages) {
            if (message.position.trading_day != today) {
                continue;
            }
            const auto [first, inserted] = first_copies.emplace(message.position.seq_no, &message);
            if (!inserted) {
                ++repeats;
                EXPECT_TRUE(first->second->payload == message.payload && first->second->key == message.key)
                    << "the copies of event " << message.position.seq_no << " differ";
            }
            if (kept.empty() || message.position.seq_no > kept.back()) {
                kept.push_back(message.position.seq_no);
            }
        }
        EXPECT_TRUE(kept == expected_) << "kept " << kept.size() << " events, and there should be " << expected_.size();
        return repeats;
    }

    // Waits for a Quill log record that contains `text`. Used only for what the log tells a person, such as the reason Kafka gives.
    bool wait_for_record(const std::string& text, std::chrono::seconds limit = std::chrono::seconds(30)) const {
        return wait_for([this, &text]() { return records_containing(text) > 0; }, limit);
    }

    external_messaging::ExternalMessagingConfiguration messaging_;
    // The Kafka settings, which SetUp fills in; a test that reaches them without them is broken.
    [[nodiscard]] external_messaging::KafkaConnectionConfiguration& kafka() {
        if (!messaging_.kafka.has_value()) {
            throw std::runtime_error("RecorderKafkaTest: the Kafka settings have not been filled in");
        }
        return *messaging_.kafka;
    }
    [[nodiscard]] const external_messaging::KafkaConnectionConfiguration& kafka() const {
        if (!messaging_.kafka.has_value()) {
            throw std::runtime_error("RecorderKafkaTest: the Kafka settings have not been filled in");
        }
        return *messaging_.kafka;
    }
    std::string topic_;
    int64_t last_record_{0};

  private:
    struct KafkaClientDeleter {
        void operator()(rd_kafka_t* client) const {
            rd_kafka_destroy(client);
        }
    };

    static std::unique_ptr<rd_kafka_t, KafkaClientDeleter> make_client(rd_kafka_type_t type, const external_messaging::KafkaProperties& properties) {
        std::unique_ptr<rd_kafka_conf_t, external_messaging::KafkaDeleter> configuration(rd_kafka_conf_new());
        std::string error(512, '\0');
        for (const auto& [name, value] : properties) {
            EXPECT_EQ(rd_kafka_conf_set(configuration.get(), name.c_str(), value.c_str(), error.data(), error.size()), RD_KAFKA_CONF_OK) << error;
        }
        std::unique_ptr<rd_kafka_t, KafkaClientDeleter> client(rd_kafka_new(type, configuration.get(), error.data(), error.size()));
        if (client != nullptr) {
            configuration.release(); // NOLINT(bugprone-unused-return-value) -- librdkafka owns the configuration now
        }
        return client;
    }

    static StoredMessage copy_of(const rd_kafka_message_t& message) {
        StoredMessage copy;
        std::string problem;
        std::tie(copy.position, problem) = KafkaMessagePosition::read_from(message);
        EXPECT_EQ(problem, "");
        rd_kafka_headers_t* headers = nullptr;
        const void* identity = nullptr;
        size_t size = 0;
        if (rd_kafka_message_headers(&message, &headers) == RD_KAFKA_RESP_ERR_NO_ERROR &&
            rd_kafka_header_get_last(headers, KafkaMessagePosition::producer_identity_header, &identity, &size) == RD_KAFKA_RESP_ERR_NO_ERROR) {
            copy.producer_identity.assign(static_cast<const char*>(identity), size);
        }
        copy.key.assign(static_cast<const char*>(message.key), message.key_len);
        const auto* payload = static_cast<const uint8_t*>(message.payload);
        copy.payload.assign(payload, payload + message.len);
        return copy;
    }

    // Outlives the recorder, whose thread uses it.
    std::unique_ptr<external_messaging::ProducerFactory> factory_;
};

TEST_F(RecorderKafkaTest, EveryEventIsPublishedInOrderAndOnlyOnce) {
    create_topic();
    publish_day(5000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);

    const std::vector<StoredMessage> messages = stored();
    ASSERT_FALSE(messages.empty());
    const StoredMessage& first = messages.front();
    EXPECT_EQ(first.position.seq_no, 2);
    EXPECT_EQ(first.position.trading_day, today);
    EXPECT_EQ(first.producer_identity, "venue-oar");
    EXPECT_EQ(first.key, "VOD");
    ASSERT_GT(first.payload.size(), 5U);
    EXPECT_EQ(std::vector<uint8_t>(first.payload.begin(), first.payload.begin() + 5), (std::vector<uint8_t>{0, 1, 2, 3, 4}));
    tell_kafka("expect-compression " + topic_ + " lz4");
}

TEST_F(RecorderKafkaTest, CompressionCanBeTurnedOff) {
    create_topic();
    kafka().compress_events = false;
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
    tell_kafka("expect-compression " + topic_ + " none");
}

TEST_F(RecorderKafkaTest, ItCanProveWhoItIsWithACertificate) {
    create_topic();
    kafka().authentication = external_messaging::KafkaAuthentication::TlsCertificate;
    kafka().bootstrap_servers = {setting("PUBSUB_KAFKA_TEST_CERTIFICATE_SERVER")};
    kafka().client_certificate_file = setting("PUBSUB_KAFKA_TEST_CLIENT_CERTIFICATE");
    kafka().client_key_file = setting("PUBSUB_KAFKA_TEST_CLIENT_KEY");
    kafka().username.clear();
    kafka().password.clear();
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

#ifdef EXTERNAL_MESSAGING_HAS_KERBEROS
class RecorderKerberosTest : public RecorderKafkaTest {
  protected:
    // Each test keeps its tickets in a file of its own, so that none finds another's.
    void log_in_with(const std::string& keytab, std::chrono::milliseconds renewal_interval) {
        const std::string tickets =
            "FILE:" + setting("PUBSUB_KAFKA_TEST_KERBEROS_TICKETS") + "/" + ::testing::UnitTest::GetInstance()->current_test_info()->name();
        ASSERT_EQ(::setenv("KRB5CCNAME", tickets.c_str(), 1), 0);
        messaging_.kafka->authentication = external_messaging::KafkaAuthentication::Kerberos;
        messaging_.kafka->bootstrap_servers = {setting("PUBSUB_KAFKA_TEST_KERBEROS_SERVER")};
        messaging_.kafka->kerberos_principal = setting("PUBSUB_KAFKA_TEST_KERBEROS_PRINCIPAL");
        messaging_.kafka->kerberos_keytab_file = keytab;
        messaging_.kafka->kerberos_renewal_interval = renewal_interval;
        messaging_.kafka->username.clear();
        messaging_.kafka->password.clear();
    }
};

// The recorder publishes half of its events, outlasts its first ticket, loses its connection, and publishes the rest over a new connection, for
// which it needs a ticket that is still good.
TEST_F(RecorderKerberosTest, ItKeepsItsTicketRenewedAndEachRenewalCausesASigchld) {
    create_topic();
    log_in_with(setting("PUBSUB_KAFKA_TEST_KERBEROS_KEYTAB"), std::chrono::seconds(3));
    // Nothing is given up on while the recorder's thread waits below, so the same client is used throughout.
    producer_.confirmation_timeout = std::chrono::minutes(3);
    const std::chrono::seconds ticket_life(std::stoi(setting("PUBSUB_KAFKA_TEST_KERBEROS_TICKET_SECONDS")));
    int signals = 0;
    publish_day(2000);
    start_recorder_disturbed_at(1000, [&signals, ticket_life]() {
        {
            const ChildSignalCounter counter;
            std::this_thread::sleep_for(ticket_life + std::chrono::seconds(5));
            signals = ChildSignalCounter::count();
        }
        tell_kafka("kill");
        tell_kafka("start");
    });
    ASSERT_TRUE(wait_until_everything_is_finished_with(std::chrono::minutes(3)));
    std::ignore = expect_every_event_once_repeats_are_discarded();
    // Kerberos says in the log when a renewal fails.
    EXPECT_EQ(records_containing("Kerberos ticket refresh failed"), 0U);
    // One for each time librdkafka ran kinit.
    EXPECT_GE(signals, ticket_life.count() / 3);
    std::cout << "SIGCHLD signals received in " << (ticket_life + std::chrono::seconds(5)).count() << " seconds, with a renewal every 3 seconds: " << signals
              << "\n";
}

TEST_F(RecorderKerberosTest, AKeyThatHasBeenReplacedIsReportedAndNothingIsPublished) {
    create_topic();
    log_in_with(setting("PUBSUB_KAFKA_TEST_KERBEROS_OLD_KEYTAB"), std::chrono::seconds(3));
    publish_day(1000);
    start_recorder();
    // Kerberos's reason reaches the person reading the log.
    EXPECT_TRUE(wait_for_record("Kerberos ticket refresh failed"));
    EXPECT_EQ(external_connection_changes(true), 0U);
}
#endif

// The server's certificate is not signed by an authority the recorder trusts. The recorder's own certificate stands in for another authority's.
TEST_F(RecorderKafkaTest, AServerWhoseCertificateIsNotTrustedIsSentNothing) {
    create_topic();
    kafka().trusted_certificates_file = setting("PUBSUB_KAFKA_TEST_CLIENT_CERTIFICATE");
    publish_day(1000);
    start_recorder();
    // The reason reaches the person reading the log.
    EXPECT_TRUE(wait_for_record("certificate verify failed"));
    EXPECT_EQ(external_connection_changes(true), 0U);
}

TEST_F(RecorderKafkaTest, AfterARestartNothingStoredIsPublishedAgain) {
    create_topic();
    publish_day(2000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    stop_recorder();
    start_recorder();
    EXPECT_TRUE(wait_for([this]() {
        return count_recorder_events<pubsub_itc_fw_app::LastStoredEventFound, pubsub_itc_fw_app::LastStoredEventFoundView>(
                   [this](const pubsub_itc_fw_app::LastStoredEventFoundView& found) {
                       return found.found == pubsub_itc_fw_app::LastStoredEvent::EventStored && found.trading_day == today && found.seq_no == expected_.back();
                   }) == 1;
    }));
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

// Nothing is confirmed while Kafka is frozen, so the recorder stops reading at its limit, with most of the day still to read.
TEST_F(RecorderKafkaTest, WhileKafkaIsFrozenReadingStopsAtTheLimitAndThenStartsAgain) {
    create_topic();
    publish_day(60'000);
    producer_.unconfirmed_high_watermark = 500;
    producer_.unconfirmed_low_watermark = 250;
    start_recorder_disturbed_at(10'000, []() { tell_kafka("freeze"); });
    ASSERT_TRUE(wait_for([this]() { return times_reading_stopped() >= 1; }));
    std::this_thread::sleep_for(std::chrono::seconds(3));
    EXPECT_LT(publisher_->recorder_finished_with.load(std::memory_order_acquire), 10'002);
    tell_kafka("thaw");
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U) << "events were published again although none failed";
}

// Far more events wait than librdkafka has sent, so most are still in its own queue. It must not give up on any of them.
TEST_F(RecorderKafkaTest, HoweverManyEventsWaitForAFrozenKafkaNoneIsGivenUp) {
    create_topic();
    publish_day(60'000);
    start_recorder_disturbed_at(10'000, []() { tell_kafka("freeze"); });
    std::this_thread::sleep_for(std::chrono::seconds(6));
    tell_kafka("thaw");
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(producers_replaced(), 0U);
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U) << "events were published again although none failed";
}

TEST_F(RecorderKafkaTest, TheRecorderIsStoppedWhileKafkaIsFrozenAndStartedAgain) {
    create_topic();
    publish_day(20'000);
    std::atomic<bool> frozen{false};
    start_recorder_disturbed_at(10'000, [&frozen]() {
        tell_kafka("freeze");
        frozen.store(true, std::memory_order_release);
    });
    ASSERT_TRUE(wait_for([&frozen]() { return frozen.load(std::memory_order_acquire); }));
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const auto started = std::chrono::steady_clock::now();
    stop_recorder();
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(3)) << "stopping waited for Kafka";
    tell_kafka("thaw");
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    expect_every_event_once_repeats_are_discarded();
}

TEST_F(RecorderKafkaTest, EventsNotConfirmedInTimeArePublishedAgain) {
    create_topic();
    publish_day(20'000);
    producer_.confirmation_timeout = std::chrono::seconds(2);
    start_recorder_disturbed_at(10'000, []() { tell_kafka("freeze"); });
    ASSERT_TRUE(wait_for([this]() { return producers_replaced(pubsub_itc_fw_app::ProducerReplacedBecause::ConfirmationTooSlow) >= 1; }));
    tell_kafka("thaw");
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    expect_every_event_once_repeats_are_discarded();
}

TEST_F(RecorderKafkaTest, KafkaIsKilledAndRestartedWhileEventsArePublished) {
    create_topic();
    publish_day(20'000);
    start_recorder_disturbed_at(10'000, []() { tell_kafka("kill"); });
    ASSERT_TRUE(wait_for([this]() { return external_connection_changes(false) >= 1; }));
    tell_kafka("start");
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    expect_every_event_once_repeats_are_discarded();
}

// Kafka refuses batches of more than a few events for good. librdkafka must not go on to store the events after the refused ones.
TEST_F(RecorderKafkaTest, EventsRefusedForGoodArePublishedAgainAndNoneAfterThemIsStoredFirst) {
    create_topic();
    publish_day(20'000);
    start_recorder_disturbed_at(10'000, [this]() { tell_kafka("limit-batches " + topic_); });
    ASSERT_TRUE(wait_for([this]() { return producers_replaced() >= 1; }));
    // The recorder learns of it from a report, or from the next event it tries to publish, whichever comes first. Kafka's reason reaches
    // the person reading the log.
    EXPECT_GE(records_containing("Message size too large"), 1U);
    const std::vector<StoredMessage> before = stored();
    ASSERT_LT(before.size(), expected_.size());
    for (size_t index = 0; index < before.size(); ++index) {
        ASSERT_EQ(before[index].position.seq_no, expected_[index]) << "an event was stored although one before it was refused";
    }
    EXPECT_LT(publisher_->recorder_finished_with.load(std::memory_order_acquire), expected_[before.size()])
        << "the recorder told the publisher that it had finished with an event that Kafka refused";
    tell_kafka("remove-batch-limit " + topic_);
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    expect_every_event_once_repeats_are_discarded();
}

TEST_F(RecorderKafkaTest, PermissionToWriteIsTakenAwayAndGivenBack) {
    create_topic();
    publish_day(20'000);
    start_recorder_disturbed_at(10'000, [this]() { tell_kafka("forbid-writing " + topic_); });
    ASSERT_TRUE(wait_for([this]() { return producers_replaced() >= 1; }));
    // Kafka's reason reaches the person reading the log.
    EXPECT_TRUE(wait_for_record("uthorization failed"));
    EXPECT_LT(publisher_->recorder_finished_with.load(std::memory_order_acquire), last_record_);
    tell_kafka("allow-writing " + topic_);
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    expect_every_event_once_repeats_are_discarded();
}

// Nothing is published after the refused event, so only Kafka's report of it can show that it was not stored.
TEST_F(RecorderKafkaTest, WhenTheLastEventIsRefusedItIsNotTakenToBeStored) {
    create_topic();
    publish_day(1000);
    start_recorder_disturbed_at(expected_.back(), [this]() { tell_kafka("forbid-writing " + topic_); });
    ASSERT_TRUE(wait_for([this]() { return producers_replaced(pubsub_itc_fw_app::ProducerReplacedBecause::EventNotStored) >= 1; }));
    EXPECT_LT(publisher_->recorder_finished_with.load(std::memory_order_acquire), expected_.back());
    tell_kafka("allow-writing " + topic_);
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

TEST_F(RecorderKafkaTest, AnEventAlreadyStoredTodayIsWhereItResumes) {
    create_topic();
    store_event(today, 501);
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    const std::vector<StoredMessage> messages = stored();
    ASSERT_GE(messages.size(), 2U);
    EXPECT_EQ(messages[1].position.seq_no, 502);
    EXPECT_EQ(messages.back().position.seq_no, expected_.back());
}

TEST_F(RecorderKafkaTest, AnEventOfAnEarlierDayIsNotWhereItResumes) {
    create_topic();
    store_event(today - 1, 500);
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

TEST_F(RecorderKafkaTest, AnEventOfALaterDayStopsAnythingBeingPublished) {
    create_topic();
    store_event(today + 1, 5);
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() {
        return count_recorder_events<pubsub_itc_fw_app::PublishingStopped, pubsub_itc_fw_app::PublishingStoppedView>(
                   [](const pubsub_itc_fw_app::PublishingStoppedView& stopped) {
                       return stopped.because == pubsub_itc_fw_app::PublishingStoppedBecause::LaterTradingDay && stopped.trading_day == today + 1;
                   }) == 1;
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_EQ(stored().size(), 1U);
}

TEST_F(RecorderKafkaTest, AMessageThatIsNotTheRecordersStopsAnythingBeingPublished) {
    create_topic();
    store_message(rd_kafka_headers_new(0));
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::CannotSay) == 1; }));
    // The reason reaches the person reading the log.
    EXPECT_GE(records_containing("the last message on the topic is not one of this program's"), 1U);
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    EXPECT_LT(publisher_->recorder_finished_with.load(std::memory_order_acquire), 2) << "the first event is record 2";
}

// Kafka keeps the order only within a partition, so a topic with two cannot be used.
TEST_F(RecorderKafkaTest, ATopicWithTwoPartitionsIsNoticed) {
    if (pubsub_itc_fw::tests_common::built_with_thread_sanitizer) {
        GTEST_SKIP() << "Kafka confirms messages out of order only when they are sent quickly enough, and under ThreadSanitizer they "
                        "mostly are not, so whether this test passes depends on timing in this build";
    }
    tell_kafka("create-topic " + topic_ + " 2");
    publish_day(20'000);
    start_recorder();
    EXPECT_TRUE(wait_for([this]() { return producers_replaced(pubsub_itc_fw_app::ProducerReplacedBecause::EventNotStored) >= 1; }));
    // The reason reaches the person reading the log.
    EXPECT_TRUE(wait_for_record("Kafka confirmed messages out of order"));
}

// The topic's next offset is far from 0, and nothing is before it.
TEST_F(RecorderKafkaTest, WhenEveryEventHasBeenRemovedTheWholeDayIsPublished) {
    create_topic();
    publish_day(2000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    stop_recorder();
    tell_kafka("empty-topic " + topic_);
    ASSERT_TRUE(stored().empty());
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::NoEventStored) == 2; }));
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_TRUE(wait_for([this]() { return stored().size() == expected_.size(); }));
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

// A topic that does not exist is not a topic that holds no event. Kafka says which it is only to a user with permission for it.
TEST_F(RecorderKafkaTest, WithoutItsTopicItSaysSoOnceAndWaits) {
    tell_kafka("allow-writing " + topic_);
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::CannotSay) == 1; }));
    // Kafka's reason reaches the person reading the log.
    EXPECT_TRUE(wait_for_record("cannot say what the last event stored is: topic " + topic_));
    EXPECT_EQ(records_containing("Unknown topic or partition"), 1U) << "the reason given is not that the topic does not exist";
    std::this_thread::sleep_for(std::chrono::seconds(2));
    EXPECT_EQ(last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::CannotSay), 1U) << "a problem that stays the same is reported once";
    EXPECT_EQ(last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::NoEventStored), 0U);
    create_topic();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

TEST_F(RecorderKafkaTest, WithNoPermissionForItsTopicItSaysSoOnceAndWaits) {
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::CannotSay) == 1; }));
    // Kafka's reason reaches the person reading the log.
    EXPECT_TRUE(wait_for_record("cannot say what the last event stored is: topic " + topic_));
    EXPECT_EQ(records_containing("Topic authorization failed (Kafka says this too of a topic that does not exist"), 1U);
    std::this_thread::sleep_for(std::chrono::seconds(2));
    EXPECT_EQ(last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::CannotSay), 1U) << "a problem that stays the same is reported once";
    create_topic();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
}

TEST_F(RecorderKafkaTest, KafkaIsNotRunningWhenTheRecorderStarts) {
    create_topic();
    tell_kafka("kill");
    publish_day(2000);
    producer_.cannot_store_alarm_after = std::chrono::seconds(3);
    start_recorder();
    EXPECT_TRUE(wait_for([this]() { return storing_changes(false) == 1; }));
    EXPECT_EQ(last_stored_event_found(pubsub_itc_fw_app::LastStoredEvent::NoEventStored), 0U);
    tell_kafka("start");
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    EXPECT_EQ(expect_every_event_once_repeats_are_discarded(), 0U);
    EXPECT_TRUE(wait_for([this]() { return storing_changes(true) == 1; }));
}

TEST_F(RecorderKafkaTest, AWrongPasswordIsReported) {
    create_topic();
    kafka().password = "not the password";
    publish_day(1000);
    producer_.cannot_store_alarm_after = std::chrono::seconds(3);
    start_recorder();
    // Kafka's reason reaches the person reading the log, and the password does not.
    EXPECT_TRUE(wait_for_record("uthentication failed"));
    EXPECT_TRUE(wait_for([this]() { return storing_changes(false) == 1; }));
    EXPECT_EQ(records_containing("not the password"), 0U) << "a password was logged";
}

// There is nothing to publish, so only librdkafka's own exchanges with Kafka can show that Kafka has gone.
TEST_F(RecorderKafkaTest, AnIdleRecorderNoticesThatKafkaHasGone) {
    create_topic();
    publish_day(1000);
    producer_.cannot_store_alarm_after = std::chrono::seconds(3);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    ASSERT_TRUE(wait_for([this]() { return external_connection_changes(true) >= 1; }));
    tell_kafka("kill");
    EXPECT_TRUE(wait_for([this]() { return external_connection_changes(false) >= 1; }, std::chrono::seconds(5)));
    EXPECT_TRUE(wait_for([this]() { return storing_changes(false) == 1; }));
    tell_kafka("start");
    EXPECT_TRUE(wait_for([this]() { return storing_changes(true) == 1; }));
    EXPECT_EQ(storing_changes(false), 1U);
}

TEST_F(RecorderKafkaTest, AnIdleRecorderNoticesThatKafkaHasStoppedAnswering) {
    create_topic();
    publish_day(1000);
    start_recorder();
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    ASSERT_TRUE(wait_for([this]() { return external_connection_changes(true) == 1; }));
    tell_kafka("freeze");
    EXPECT_TRUE(wait_for([this]() { return external_connection_changes(false) >= 1; }, std::chrono::seconds(40)));
    tell_kafka("thaw");
    EXPECT_TRUE(wait_for([this]() { return external_connection_changes(true) == 2; }));
}

// The arbiter does not answer, so this recorder never leads.
TEST_F(RecorderKafkaTest, ARecorderThatDoesNotLeadNoticesThatKafkaHasGoneAndIsBack) {
    create_topic();
    publish_day(1000);
    start_arbiter();
    arbiter_->answering.store(false, std::memory_order_release);
    producer_.cannot_store_alarm_after = std::chrono::seconds(3);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return external_connection_changes(true) >= 1; }));
    // Longer than librdkafka goes without refreshing what it knows of the topic, so the connection is one that lasts.
    std::this_thread::sleep_for(std::chrono::seconds(25));
    EXPECT_EQ(external_connection_changes(false), 0U);
    tell_kafka("kill");
    EXPECT_TRUE(wait_for([this]() { return external_connection_changes(false) >= 1; }, std::chrono::seconds(5)));
    EXPECT_TRUE(wait_for([this]() { return cannot_store_said(Role::NotLeading) == 1; }));
    tell_kafka("start");
    EXPECT_TRUE(wait_for([this]() { return can_store_again_said(Role::NotLeading) == 1; }));
    EXPECT_EQ(cannot_store_said(Role::NotLeading), 1U);
    EXPECT_TRUE(stored().empty());
}

TEST_F(RecorderKafkaTest, ARecorderThatDoesNotLeadNoticesThatKafkaHasStoppedAnswering) {
    create_topic();
    publish_day(1000);
    start_arbiter();
    arbiter_->answering.store(false, std::memory_order_release);
    start_recorder();
    ASSERT_TRUE(wait_for([this]() { return external_connection_changes(true) == 1; }));
    tell_kafka("freeze");
    EXPECT_TRUE(wait_for([this]() { return external_connection_changes(false) >= 1; }, std::chrono::seconds(40)));
    tell_kafka("thaw");
    EXPECT_TRUE(wait_for([this]() { return external_connection_changes(true) == 2; }));
}

// The lease is lost while events are on their way to Kafka, so some of them may be stored afterwards.
TEST_F(RecorderKafkaTest, ARecorderStopsLeadingWhileItPublishesAndThenLeadsAgain) {
    create_topic();
    publish_day(60'000);
    start_arbiter();
    start_recorder_disturbed_at(20'000, [this]() {
        arbiter_->answering.store(false, std::memory_order_release);
        // Longer than a lease lasts.
        std::this_thread::sleep_for(std::chrono::seconds(2));
    });
    ASSERT_TRUE(wait_for([this]() { return times_stopped_leading() == 1; }));
    const size_t stored_by_then = stored().size();
    EXPECT_LT(stored_by_then, expected_.size());
    std::this_thread::sleep_for(std::chrono::seconds(1));
    EXPECT_EQ(stored().size(), stored_by_then) << "events were published by a recorder that does not lead";
    arbiter_->answering.store(true, std::memory_order_release);
    ASSERT_TRUE(wait_until_everything_is_finished_with());
    static_cast<void>(expect_every_event_once_repeats_are_discarded());
    EXPECT_EQ(times_began_to_lead(), 2U);
}

} // namespaces
