// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file KafkaProducerTest.cpp
 * @brief Tests of the Kafka producer, its clients and the thread that collects their reports, against a Kafka cluster that
 *        librdkafka runs inside the test process (librdkafka/rdkafka_mock.h).
 *
 * The cluster's brokers speak Kafka's own protocol over TCP on this machine, so the producer and its readers talk to them as they
 * would to a real Kafka. The test can make a broker refuse a request, stop accepting connections, or report an error for a topic,
 * which a real Kafka rarely does when asked. What the cluster cannot check is encryption and authentication: it accepts only
 * unencrypted connections, so the test leaves out those properties. scripts/kafka_deployment_test.py checks them with a real Kafka.
 *
 * The producer belongs to a real application thread on a real reactor, as in TestProducerTest.cpp, and the report thread is the one
 * the program runs.
 */

#include <sys/types.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <gtest/gtest.h>
#include <librdkafka/rdkafka.h>
#include <librdkafka/rdkafka_mock.h>

#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/KafkaAuthentication.hpp>
#include <external_messaging/KafkaConnectionConfiguration.hpp>
#include <external_messaging/KafkaDeleter.hpp>
#include <external_messaging/KafkaMessagePosition.hpp>
#include <external_messaging/KafkaProducer.hpp>
#include <external_messaging/KafkaProperties.hpp>
#include <external_messaging/KafkaReportThread.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/RegisteredSchema.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ReactorConfiguration.hpp>
#include <pubsub_itc_fw/ServiceRegistry.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/ThreadWithJoinTimeout.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/tests_common/LoggerWithSink.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

namespace external_messaging::tests {

namespace {

using Kind = ProducerReport::Kind;

constexpr int32_t today = 20'261'225;
constexpr int32_t registry_id = 0x0102'0304;
constexpr int32_t schema_version = 3;
constexpr const char* schema_name = "OrderEvent";
constexpr const char* topic_prefix = "venue.";
constexpr const char* full_topic_name = "venue.order_events";
constexpr const char* message_key = "ABC";

// The number Kafka's protocol gives to a request to store messages. librdkafka's own name for it is in a header it does not install.
constexpr int16_t produce_request = 0;

// librdkafka reports which brokers it is connected to once a second, so a connection is reported within about that.
constexpr auto report_time_limit = std::chrono::seconds(20);

const pubsub_itc_fw::ThreadID publishing_thread_id{1};
const pubsub_itc_fw::ThreadID report_thread_id{2};

enum class ExternalTopic : uint8_t { order_events };

std::string_view to_string([[maybe_unused]] ExternalTopic topic) {
    return "order_events";
}

const DeclaredTopic order_events{ExternalTopic::order_events};

// A Kafka cluster of one broker, run by librdkafka's threads inside this process. librdkafka attaches a cluster to a client of its
// own, which does nothing else.
class MockKafkaCluster {
  public:
    ~MockKafkaCluster() {
        rd_kafka_mock_cluster_destroy(cluster_);
        rd_kafka_destroy(owner_);
    }

    MockKafkaCluster() {
        std::unique_ptr<rd_kafka_conf_t, KafkaDeleter> configuration(rd_kafka_conf_new());
        std::string error(512, '\0');
        owner_ = rd_kafka_new(RD_KAFKA_PRODUCER, configuration.get(), error.data(), error.size());
        if (owner_ == nullptr) {
            throw pubsub_itc_fw::PubSubItcException(fmt::format("MockKafkaCluster: librdkafka could not make a client: {}", error.data()));
        }
        // The client has taken the configuration.
        configuration.release(); // NOLINT(bugprone-unused-return-value) -- librdkafka owns the configuration now
        constexpr int one_broker = 1;
        cluster_ = rd_kafka_mock_cluster_new(owner_, one_broker);
        if (cluster_ == nullptr) {
            rd_kafka_destroy(owner_);
            throw pubsub_itc_fw::PubSubItcException("MockKafkaCluster: librdkafka could not start the cluster");
        }
    }

    MockKafkaCluster(const MockKafkaCluster&) = delete;
    MockKafkaCluster& operator=(const MockKafkaCluster&) = delete;

    [[nodiscard]] rd_kafka_mock_cluster_t* get() const {
        return cluster_;
    }

    [[nodiscard]] std::string bootstrap_servers() const {
        return rd_kafka_mock_cluster_bootstraps(cluster_);
    }

  private:
    rd_kafka_t* owner_{nullptr};
    rd_kafka_mock_cluster_t* cluster_{nullptr};
};

// The properties the program would use, less the encryption and authentication the cluster cannot do, pointed at the cluster, with
// any given in `changes` put in place of the program's own.
KafkaProperties for_the_cluster(const KafkaProperties& properties, const std::string& bootstrap_servers, const KafkaProperties& changes = {}) {
    const auto is_left_out = [&changes](const std::string& name) {
        for (const auto& change : changes) {
            if (change.first == name) {
                return true;
            }
        }
        return name.rfind("ssl.", 0) == 0 || name.rfind("sasl.", 0) == 0 || name == "enable.ssl.certificate.verification" || name == "security.protocol" ||
               name == "bootstrap.servers";
    };
    KafkaProperties result;
    for (const auto& [name, value] : properties) {
        if (!is_left_out(name)) {
            result.emplace_back(name, value);
        }
    }
    result.emplace_back("bootstrap.servers", bootstrap_servers);
    result.emplace_back("security.protocol", "plaintext");
    result.insert(result.end(), changes.begin(), changes.end());
    return result;
}

KafkaConnectionConfiguration make_connection() {
    KafkaConnectionConfiguration connection;
    connection.bootstrap_servers = {"replaced:9093"};
    connection.topic_prefix = topic_prefix;
    connection.authentication = KafkaAuthentication::ScramSha512;
    connection.schemas = {RegisteredSchema{schema_name, schema_version, registry_id}};
    return connection;
}

// One message as it is stored in Kafka.
struct StoredMessage {
    std::string key;
    std::vector<uint8_t> value;
    std::vector<std::pair<std::string, std::string>> headers;
};

// Every message stored on the topic, read with a client of the test's own.
std::vector<StoredMessage> read_every_message(const std::string& bootstrap_servers, size_t expected) {
    std::unique_ptr<rd_kafka_conf_t, KafkaDeleter> configuration(rd_kafka_conf_new());
    std::string error(512, '\0');
    EXPECT_EQ(rd_kafka_conf_set(configuration.get(), "bootstrap.servers", bootstrap_servers.c_str(), error.data(), error.size()), RD_KAFKA_CONF_OK);
    rd_kafka_t* consumer = rd_kafka_new(RD_KAFKA_CONSUMER, configuration.release(), error.data(), error.size());
    EXPECT_NE(consumer, nullptr) << error;
    if (consumer == nullptr) {
        return {};
    }
    rd_kafka_topic_t* topic = rd_kafka_topic_new(consumer, full_topic_name, nullptr);
    EXPECT_EQ(rd_kafka_consume_start(topic, 0, RD_KAFKA_OFFSET_BEGINNING), 0);
    std::vector<StoredMessage> messages;
    const auto deadline = std::chrono::steady_clock::now() + report_time_limit;
    constexpr int wait_milliseconds = 100;
    while (messages.size() < expected && std::chrono::steady_clock::now() < deadline) {
        rd_kafka_message_t* message = rd_kafka_consume(topic, 0, wait_milliseconds);
        if (message == nullptr) {
            continue;
        }
        if (message->err == RD_KAFKA_RESP_ERR_NO_ERROR) {
            StoredMessage stored;
            stored.key.assign(static_cast<const char*>(message->key), message->key_len);
            const auto* payload = static_cast<const uint8_t*>(message->payload);
            // librdkafka gives the payload as a pointer and a length.
            stored.value.assign(payload, payload + message->len); // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
            rd_kafka_headers_t* headers = nullptr;
            if (rd_kafka_message_headers(message, &headers) == RD_KAFKA_RESP_ERR_NO_ERROR) {
                const char* name = nullptr;
                const void* value = nullptr;
                size_t size = 0;
                for (size_t index = 0; rd_kafka_header_get_all(headers, index, &name, &value, &size) == RD_KAFKA_RESP_ERR_NO_ERROR; ++index) {
                    stored.headers.emplace_back(name, std::string(static_cast<const char*>(value), size));
                }
            }
            messages.push_back(std::move(stored));
        }
        rd_kafka_message_destroy(message);
    }
    rd_kafka_consume_stop(topic, 0);
    rd_kafka_topic_destroy(topic);
    rd_kafka_destroy(consumer);
    return messages;
}

// Stores one message on the topic that this program did not write, with the headers given, and waits until it is stored.
void store_message_of_another_program(const std::string& bootstrap_servers, const std::vector<std::pair<std::string, std::string>>& headers) {
    std::unique_ptr<rd_kafka_conf_t, KafkaDeleter> configuration(rd_kafka_conf_new());
    std::string error(512, '\0');
    ASSERT_EQ(rd_kafka_conf_set(configuration.get(), "bootstrap.servers", bootstrap_servers.c_str(), error.data(), error.size()), RD_KAFKA_CONF_OK);
    rd_kafka_t* producer = rd_kafka_new(RD_KAFKA_PRODUCER, configuration.release(), error.data(), error.size());
    ASSERT_NE(producer, nullptr) << error;
    rd_kafka_headers_t* kafka_headers = rd_kafka_headers_new(headers.size());
    for (const auto& [name, value] : headers) {
        rd_kafka_header_add(kafka_headers, name.c_str(), static_cast<ssize_t>(name.size()), value.data(), static_cast<ssize_t>(value.size()));
    }
    const std::string payload = "not an event of this program's";
    // Given as an array, as KafkaProducer gives them. librdkafka's macros for rd_kafka_producev expand to GNU statement
    // expressions, which the clang build refuses. rd_kafka_vu_t is librdkafka's C union of the kinds of argument.
    std::array<rd_kafka_vu_t, 4> arguments{};
    arguments[0].vtype = RD_KAFKA_VTYPE_TOPIC;
    arguments[0].u.cstr = full_topic_name; // NOLINT(cppcoreguidelines-pro-type-union-access)
    arguments[1].vtype = RD_KAFKA_VTYPE_MSGFLAGS;
    arguments[1].u.i = RD_KAFKA_MSG_F_COPY; // NOLINT(cppcoreguidelines-pro-type-union-access)
    arguments[2].vtype = RD_KAFKA_VTYPE_VALUE;
    // librdkafka copies the payload and does not change it.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast) -- the pointer librdkafka takes is not const
    arguments[2].u.mem.ptr = const_cast<char*>(payload.data()); // NOLINT(cppcoreguidelines-pro-type-union-access)
    arguments[2].u.mem.size = payload.size();                   // NOLINT(cppcoreguidelines-pro-type-union-access)
    arguments[3].vtype = RD_KAFKA_VTYPE_HEADERS;
    arguments[3].u.headers = kafka_headers; // NOLINT(cppcoreguidelines-pro-type-union-access)
    rd_kafka_error_t* const error_result = rd_kafka_produceva(producer, arguments.data(), arguments.size());
    EXPECT_EQ(error_result, nullptr) << rd_kafka_error_string(error_result);
    if (error_result != nullptr) {
        rd_kafka_error_destroy(error_result);
        rd_kafka_headers_destroy(kafka_headers);
    }
    constexpr int flush_milliseconds = 10'000;
    EXPECT_EQ(rd_kafka_flush(producer, flush_milliseconds), RD_KAFKA_RESP_ERR_NO_ERROR);
    rd_kafka_destroy(producer);
}

// Owns the producer, as a publishing program's thread does, and keeps every report it is sent.
class PublishingThread : public pubsub_itc_fw::ApplicationThread {
  public:
    using MakeProducer = std::function<std::unique_ptr<KafkaProducer>(ProducerReportSender)>;

    PublishingThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, MakeProducer make_producer)
        : ApplicationThread(token, logger, reactor, "PublishingThread", publishing_thread_id, pubsub_itc_fw::tests_common::make_queue_config(),
                            pubsub_itc_fw::tests_common::make_allocator_config("PublishingPool"), pubsub_itc_fw::ApplicationThreadConfiguration{})
        , make_producer_(std::move(make_producer)) {}

    // Has this thread call `work` with its producer, and waits until it has.
    void run_on_thread(std::function<void(KafkaProducer&)> work) {
        {
            const std::lock_guard<std::mutex> lock(mutex_);
            work_ = std::move(work);
        }
        while (true) {
            {
                const std::lock_guard<std::mutex> lock(mutex_);
                if (work_ == nullptr) {
                    return;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    [[nodiscard]] std::vector<ProducerReport> reports() const {
        const std::lock_guard<std::mutex> lock(mutex_);
        return reports_;
    }

    std::atomic<bool> ready{false};

  protected:
    void on_app_ready_event() override {
        producer_ = make_producer_(ProducerReportSender(get_reactor(), get_thread_id()));
        start_timer(create_timer(pubsub_itc_fw::TimerType(pubsub_itc_fw::TimerType::Recurring)), std::chrono::milliseconds(1));
        ready.store(true, std::memory_order_release);
    }

    void on_timer_event([[maybe_unused]] pubsub_itc_fw::TimerID id) override {
        const std::lock_guard<std::mutex> lock(mutex_);
        if (work_ != nullptr) {
            work_(*producer_);
            work_ = nullptr;
        }
    }

    void on_itc_message(const pubsub_itc_fw::EventMessage& message) override {
        const std::unique_ptr<ProducerReport> report = pubsub_itc_fw::take_carried<ProducerReport>(message);
        ASSERT_NE(report, nullptr);
        const std::lock_guard<std::mutex> lock(mutex_);
        reports_.push_back(*report);
    }

    void on_termination_event([[maybe_unused]] const std::string& reason) override {
        producer_.reset();
    }

  private:
    MakeProducer make_producer_;
    std::unique_ptr<KafkaProducer> producer_;
    mutable std::mutex mutex_;
    std::function<void(KafkaProducer&)> work_;
    std::vector<ProducerReport> reports_;
};

} // un-named namespace

class KafkaProducerTest : public ::testing::Test {
  protected:
    void SetUp() override {
        logger_ = std::make_unique<pubsub_itc_fw::tests_common::LoggerWithSink>(pubsub_itc_fw::FwLogLevel::Info);
        constexpr int one_partition = 1;
        constexpr int one_copy = 1;
        ASSERT_EQ(rd_kafka_mock_topic_create(cluster_.get(), full_topic_name, one_partition, one_copy), RD_KAFKA_RESP_ERR_NO_ERROR);
    }

    void TearDown() override {
        if (reactor_ != nullptr) {
            stop_program();
        }
        logger_.reset();
    }

    // Starts the program, with `producer_changes` put in place of the producer's own properties of the same names.
    void start_program(const KafkaProperties& producer_changes = {}) {
        const KafkaConnectionConfiguration connection = make_connection();
        const std::string servers = cluster_.bootstrap_servers();
        const KafkaProperties producer_properties = for_the_cluster(make_producer_properties(connection, "producer"), servers, producer_changes);
        const KafkaProperties watching_properties = for_the_cluster(make_watching_properties(connection, "watcher"), servers);
        const KafkaProperties reader_properties = for_the_cluster(make_reader_properties(connection, "reader"), servers);

        pubsub_itc_fw::ReactorConfiguration configuration{};
        configuration.inactivity_check_interval_ = std::chrono::milliseconds(100);
        configuration.shutdown_timeout_ = std::chrono::milliseconds(1000);
        configuration.metrics_configuration.enabled = false;
        reactor_ = std::make_unique<pubsub_itc_fw::Reactor>(configuration, services_, logger_->logger);
        const std::shared_ptr<KafkaReportThread> report_thread = KafkaReportThread::add_to(logger_->logger, *reactor_, report_thread_id, reader_properties);
        thread_ = pubsub_itc_fw::ApplicationThread::create<PublishingThread>(
            logger_->logger, *reactor_, [connection, producer_properties, watching_properties, report_thread](ProducerReportSender sender) {
                return std::make_unique<KafkaProducer>(connection, producer_properties, watching_properties, report_thread, sender, "oar");
            });
        reactor_->register_thread(thread_);
        pubsub_itc_fw::Reactor& running = *reactor_;
        runner_ = std::make_unique<pubsub_itc_fw::ThreadWithJoinTimeout>([&running]() { running.run(); });
        ASSERT_TRUE(wait_for([this]() { return thread_->ready.load(std::memory_order_acquire); }));
    }

    void stop_program() {
        reactor_->shutdown("test complete");
        runner_->join();
        runner_.reset();
        thread_.reset();
        reactor_.reset();
    }

    static bool wait_for(const std::function<bool()>& condition) {
        const auto deadline = std::chrono::steady_clock::now() + report_time_limit;
        while (!condition()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    // The reports of one kind that have arrived so far.
    [[nodiscard]] std::vector<ProducerReport> reports_of(Kind kind) const {
        std::vector<ProducerReport> result;
        for (const ProducerReport& report : thread_->reports()) {
            if (report.kind == kind) {
                result.push_back(report);
            }
        }
        return result;
    }

    [[nodiscard]] bool wait_for_report(Kind kind, size_t count = 1) const {
        return wait_for([this, kind, count]() { return reports_of(kind).size() >= count; });
    }

    [[nodiscard]] bool wait_until_confirmed(int64_t seq_no) const {
        return wait_for([this, seq_no]() {
            const std::vector<ProducerReport> confirmed = reports_of(Kind::ConfirmedThrough);
            return !confirmed.empty() && confirmed.back().seq_no == seq_no;
        });
    }

    static std::tuple<PublishOutcome, std::string> publish_one(KafkaProducer& producer, int64_t seq_no, const std::vector<uint8_t>& payload) {
        const ExternalMessage message{order_events, message_key, payload.data(), payload.size(), schema_name, schema_version, today, seq_no};
        return producer.publish(message);
    }

    // Publishes the messages first to last, each with a payload of two bytes, and returns how many were accepted.
    int publish(int64_t first, int64_t last) {
        int accepted = 0;
        thread_->run_on_thread([&accepted, first, last](KafkaProducer& producer) {
            for (int64_t seq_no = first; seq_no <= last; ++seq_no) {
                const std::vector<uint8_t> payload{static_cast<uint8_t>(seq_no), 9};
                accepted += std::get<0>(publish_one(producer, seq_no, payload)) == PublishOutcome::Accepted ? 1 : 0;
            }
        });
        return accepted;
    }

    int64_t start_producer() {
        int64_t number = 0;
        thread_->run_on_thread([&number](KafkaProducer& producer) { number = producer.start_producer(); });
        return number;
    }

    void request_last_stored_event() {
        thread_->run_on_thread([](KafkaProducer& producer) { producer.request_last_stored_event(order_events); });
    }

    MockKafkaCluster cluster_;
    const pubsub_itc_fw::ServiceRegistry services_;
    std::unique_ptr<pubsub_itc_fw::tests_common::LoggerWithSink> logger_;
    std::unique_ptr<pubsub_itc_fw::Reactor> reactor_;
    std::shared_ptr<PublishingThread> thread_;
    std::unique_ptr<pubsub_itc_fw::ThreadWithJoinTimeout> runner_;
};

TEST_F(KafkaProducerTest, MessagesAreStoredInOrderWithTheSchemaNumberInFrontAndTheirPositionInHeaders) {
    start_program();
    ASSERT_EQ(start_producer(), 1);
    ASSERT_TRUE(wait_for_report(Kind::Connected));
    ASSERT_EQ(publish(1, 3), 3);
    ASSERT_TRUE(wait_until_confirmed(3));
    const ProducerReport last = reports_of(Kind::ConfirmedThrough).back();
    EXPECT_EQ(last.trading_day, today);
    EXPECT_EQ(last.messages_confirmed, 3);
    EXPECT_EQ(last.producer_number, 1);
    EXPECT_EQ(reports_of(Kind::Connected)[0].producer_number, 1);

    const std::vector<StoredMessage> stored = read_every_message(cluster_.bootstrap_servers(), 3);
    ASSERT_EQ(stored.size(), 3U);
    const StoredMessage& second = stored[1];
    EXPECT_EQ(second.key, message_key);
    EXPECT_EQ(second.value, (std::vector<uint8_t>{0, 0x01, 0x02, 0x03, 0x04, 2, 9}));
    const std::vector<std::pair<std::string, std::string>> expected_headers{{KafkaMessagePosition::trading_day_header, std::to_string(today)},
                                                                            {KafkaMessagePosition::seq_no_header, "2"},
                                                                            {KafkaMessagePosition::producer_identity_header, "oar"}};
    EXPECT_EQ(second.headers, expected_headers);
    EXPECT_EQ(stored[0].value.back(), 9);
    EXPECT_EQ(stored[2].value[5], 3);
}

TEST_F(KafkaProducerTest, TheLastEventStoredIsFoundAfterTheProgramStartsAgain) {
    start_program();
    ASSERT_EQ(start_producer(), 1);
    ASSERT_EQ(publish(1, 4), 4);
    ASSERT_TRUE(wait_until_confirmed(4));
    stop_program();

    start_program();
    request_last_stored_event();
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEvent));
    const ProducerReport answer = reports_of(Kind::LastStoredEvent)[0];
    EXPECT_EQ(answer.trading_day, today);
    EXPECT_EQ(answer.seq_no, 4);
    EXPECT_TRUE(reports_of(Kind::ConfirmedThrough).empty()) << "the new program was told of the old one's messages";
}

TEST_F(KafkaProducerTest, AnEmptyTopicHoldsNoEvent) {
    start_program();
    request_last_stored_event();
    ASSERT_TRUE(wait_for_report(Kind::NoEventStored));
    EXPECT_TRUE(reports_of(Kind::LastStoredEventUnknown).empty());
}

TEST_F(KafkaProducerTest, ALastMessageWithoutThisProgramsHeadersIsNotTakenForAnEvent) {
    store_message_of_another_program(cluster_.bootstrap_servers(), {});
    start_program();
    request_last_stored_event();
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEventUnknown));
    const std::string reason = reports_of(Kind::LastStoredEventUnknown)[0].reason;
    EXPECT_NE(reason.find(full_topic_name), std::string::npos) << reason;
    EXPECT_NE(reason.find("not one of this program's"), std::string::npos) << reason;
    EXPECT_NE(reason.find("no header"), std::string::npos) << reason;
}

TEST_F(KafkaProducerTest, ALastMessageWhoseSequenceNumberIsNotANumberIsNotTakenForAnEvent) {
    store_message_of_another_program(cluster_.bootstrap_servers(),
                                     {{KafkaMessagePosition::trading_day_header, std::to_string(today)}, {KafkaMessagePosition::seq_no_header, "12x"}});
    start_program();
    request_last_stored_event();
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEventUnknown));
    const std::string reason = reports_of(Kind::LastStoredEventUnknown)[0].reason;
    EXPECT_NE(reason.find("seq_no does not hold a number above 0"), std::string::npos) << reason;
}

TEST_F(KafkaProducerTest, ATopicKafkaRefusesToDescribeGivesNoAnswer) {
    // librdkafka asks the broker the cluster names as its controller to describe a topic, and the cluster names none until told to.
    constexpr int32_t the_only_broker = 1;
    rd_kafka_mock_set_controller_id(cluster_.get(), the_only_broker);
    rd_kafka_mock_topic_set_error(cluster_.get(), full_topic_name, RD_KAFKA_RESP_ERR_TOPIC_AUTHORIZATION_FAILED);
    start_program();
    request_last_stored_event();
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEventUnknown));
    EXPECT_TRUE(reports_of(Kind::NoEventStored).empty()) << "a topic that could not be read was taken for an empty one";
    const std::string reason = reports_of(Kind::LastStoredEventUnknown)[0].reason;
    EXPECT_NE(reason.find(full_topic_name), std::string::npos) << reason;
    EXPECT_NE(reason.find("Topic authorization failed"), std::string::npos) << reason;
    EXPECT_NE(reason.find("no permission"), std::string::npos) << reason;
}

TEST_F(KafkaProducerTest, AMessageKafkaRefusesBreaksTheProducerUntilItIsStartedAgain) {
    start_program();
    ASSERT_EQ(start_producer(), 1);
    ASSERT_TRUE(wait_for_report(Kind::Connected));
    constexpr size_t one_refusal = 1;
    // librdkafka's mock cluster takes the errors to give as further arguments, one_refusal of them.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg,hicpp-vararg)
    rd_kafka_mock_push_request_errors(cluster_.get(), produce_request, one_refusal, RD_KAFKA_RESP_ERR_TOPIC_AUTHORIZATION_FAILED);
    ASSERT_EQ(publish(1, 1), 1);
    ASSERT_TRUE(wait_for_report(Kind::Failed));
    const ProducerReport failed = reports_of(Kind::Failed)[0];
    EXPECT_EQ(failed.seq_no, 1);
    EXPECT_EQ(failed.trading_day, today);
    EXPECT_EQ(failed.reason.find("Broker: Topic authorization failed"), 0U) << failed.reason;
    EXPECT_NE(failed.reason.find("gap-less"), std::string::npos) << failed.reason;
    EXPECT_TRUE(reports_of(Kind::ConfirmedThrough).empty());

    thread_->run_on_thread([](KafkaProducer& producer) {
        const std::vector<uint8_t> payload{1};
        const auto [outcome, reason] = publish_one(producer, 2, payload);
        EXPECT_EQ(outcome, PublishOutcome::ProducerBroken);
        EXPECT_FALSE(reason.empty());
    });

    ASSERT_EQ(start_producer(), 2);
    ASSERT_EQ(publish(1, 2), 2);
    ASSERT_TRUE(wait_until_confirmed(2));
    const ProducerReport confirmed = reports_of(Kind::ConfirmedThrough).back();
    EXPECT_EQ(confirmed.producer_number, 2);
    EXPECT_EQ(confirmed.messages_confirmed, 2) << "the new producer counts from the beginning";
}

TEST_F(KafkaProducerTest, AMessageLargerThanKafkaAcceptsIsRefusedAtOnce) {
    start_program();
    ASSERT_EQ(start_producer(), 1);
    constexpr size_t larger_than_a_message_may_be = 1'100'000;
    thread_->run_on_thread([](KafkaProducer& producer) {
        const std::vector<uint8_t> payload(larger_than_a_message_may_be, 7);
        const auto [outcome, reason] = publish_one(producer, 1, payload);
        EXPECT_EQ(outcome, PublishOutcome::TooLarge);
        EXPECT_FALSE(reason.empty());
    });
    ASSERT_EQ(publish(1, 1), 1) << "a refusal for size broke the producer";
    ASSERT_TRUE(wait_until_confirmed(1));
}

TEST_F(KafkaProducerTest, WhileKafkaCannotBeReachedMessagesWaitUntilTheLimitAndAreStoredWhenItCanBe) {
    start_program({{"queue.buffering.max.messages", "2"}});
    ASSERT_EQ(start_producer(), 1);
    ASSERT_TRUE(wait_for_report(Kind::Connected));
    constexpr int32_t every_broker = -1;
    ASSERT_EQ(rd_kafka_mock_broker_set_down(cluster_.get(), every_broker), RD_KAFKA_RESP_ERR_NO_ERROR);
    ASSERT_TRUE(wait_for_report(Kind::Disconnected));
    EXPECT_FALSE(reports_of(Kind::Disconnected)[0].reason.empty());

    ASSERT_EQ(publish(1, 2), 2);
    thread_->run_on_thread([](KafkaProducer& producer) {
        const std::vector<uint8_t> payload{3};
        const auto [outcome, reason] = publish_one(producer, 3, payload);
        EXPECT_EQ(outcome, PublishOutcome::QueueFull);
        EXPECT_FALSE(reason.empty());
    });

    ASSERT_EQ(rd_kafka_mock_broker_set_up(cluster_.get(), every_broker), RD_KAFKA_RESP_ERR_NO_ERROR);
    ASSERT_TRUE(wait_until_confirmed(2));
    ASSERT_TRUE(wait_for_report(Kind::Connected, 2));
    EXPECT_EQ(read_every_message(cluster_.bootstrap_servers(), 2).size(), 2U);
}

TEST_F(KafkaProducerTest, WhileItOnlyReadsItReportsItsConnectionAndPublishesNothing) {
    start_program();
    int64_t number = 0;
    thread_->run_on_thread([&number](KafkaProducer& producer) {
        number = producer.only_read(order_events);
        const std::vector<uint8_t> payload{1};
        EXPECT_THROW(static_cast<void>(publish_one(producer, 1, payload)), pubsub_itc_fw::PreconditionAssertion);
    });
    EXPECT_EQ(number, 1);
    ASSERT_TRUE(wait_for_report(Kind::Connected));
    EXPECT_EQ(reports_of(Kind::Connected)[0].producer_number, 1);

    ASSERT_EQ(start_producer(), 2);
    ASSERT_EQ(publish(1, 1), 1);
    ASSERT_TRUE(wait_until_confirmed(1));
    EXPECT_EQ(reports_of(Kind::ConfirmedThrough).back().producer_number, 2);
}

TEST_F(KafkaProducerTest, AProducerLibrdkafkaCannotMakeSaysWhyWhenItIsUsed) {
    start_program({{"no.such.property", "1"}});
    ASSERT_EQ(start_producer(), 1);
    thread_->run_on_thread([](KafkaProducer& producer) {
        const std::vector<uint8_t> payload{1};
        const auto [outcome, reason] = publish_one(producer, 1, payload);
        EXPECT_EQ(outcome, PublishOutcome::ProducerBroken);
        EXPECT_NE(reason.find("no.such.property"), std::string::npos) << reason;
    });
    request_last_stored_event();
    ASSERT_TRUE(wait_for_report(Kind::LastStoredEventUnknown));
    const std::string reason = reports_of(Kind::LastStoredEventUnknown)[0].reason;
    EXPECT_NE(reason.find("no.such.property"), std::string::npos) << reason;
}

} // namespaces
