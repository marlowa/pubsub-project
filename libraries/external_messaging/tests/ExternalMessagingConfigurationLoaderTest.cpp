// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <stdlib.h> // NOLINT(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's setenv and unsetenv, which <cstdlib> does not declare

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/ConsumerStart.hpp>
#include <external_messaging/DeclaredTopic.hpp>
#include <external_messaging/ExternalMessagingSystem.hpp>
#include <external_messaging/KafkaAuthentication.hpp>

#include <external_messaging/ExternalMessagingConfiguration.hpp>
#include <external_messaging/ExternalMessagingConfigurationLoader.hpp>
#include <external_messaging/ProgramTopic.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

namespace external_messaging::tests {

namespace {

enum class ExternalTopic : uint8_t { order_events, trade_events };

std::string_view to_string(ExternalTopic topic) {
    return topic == ExternalTopic::order_events ? "order_events" : "trade_events";
}

const std::vector<ProgramTopic> no_topics;
const std::vector<ProgramTopic> order_events{{DeclaredTopic(ExternalTopic::order_events), "OrderEvent", 3}};
const std::vector<ExternalMessagingSystem> every_system{ExternalMessagingSystem::Test, ExternalMessagingSystem::Kafka};

// What an error message that lists the ways of logging in to Kafka ends with.
#ifdef EXTERNAL_MESSAGING_HAS_KERBEROS
const std::string and_kerberos = ", kerberos";
#else
const std::string and_kerberos;
#endif

const std::string password_variable = "EXTERNAL_MESSAGING_TEST_PASSWORD";
const std::string password = "correct-horse";

} // un-named namespace

class ExternalMessagingConfigurationLoaderTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("external_messaging_configuration_test");
        certificates_ = directory_ + "/certificates.pem";
        std::ofstream(certificates_) << "not a real certificate\n";
        ASSERT_EQ(::setenv(password_variable.c_str(), password.c_str(), 1), 0);
        text_ = R"([other]
key = "another section's keys are not this loader's business"

[external_messaging]
system = "kafka"
producer_identity = "oar"
producer_topics = ["order_events"]
confirmation_timeout = "30s"
retry_delay = "500ms"
cannot_store_alarm_after = "60s"
unconfirmed_high_watermark = 50000
unconfirmed_low_watermark = 25000

[external_messaging.pulsar]
service_url = "unused"

[external_messaging.kafka]
bootstrap_servers = ["kafka1:9093", "[::1]:9094"]
topic_prefix = "prod.venue."
trusted_certificates_file = "CERTIFICATES"
authentication = "scram_sha_512"
username = "oar_user"
password_environment_variable = "EXTERNAL_MESSAGING_TEST_PASSWORD"
compress_events = true

[external_messaging.kafka.registry]
url = "https://registry:8443"
trusted_certificates_file = "CERTIFICATES"
username = "registry_user"
password_environment_variable = "EXTERNAL_MESSAGING_TEST_PASSWORD"
startup_check_timeout = "5s"

[[external_messaging.kafka.schemas]]
message = "OrderEvent"
version = 3
registry_id = 17
)";
        replace("CERTIFICATES", certificates_);
        replace("CERTIFICATES", certificates_);
    }

    void TearDown() override {
        ::unsetenv(password_variable.c_str());
        std::filesystem::remove_all(directory_);
    }

    // Replaces the first place where `before` is found in the configuration's text.
    void replace(const std::string& before, const std::string& after) {
        const size_t position = text_.find(before);
        ASSERT_NE(position, std::string::npos) << "the configuration does not hold: " << before;
        text_.replace(position, before.size(), after);
    }

    ExternalMessagingConfiguration load(const std::vector<ProgramTopic>& produces = order_events, const std::vector<ProgramTopic>& consumes = no_topics,
                                        const std::vector<ExternalMessagingSystem>& available = every_system) {
        const auto [parsed, error] = toml_.load_string(text_);
        EXPECT_TRUE(parsed) << error;
        return ExternalMessagingConfigurationLoader::load(toml_, produces, consumes, available);
    }

    // What is wrong with the configuration, one problem to a line; empty if it is accepted.
    std::string problems(const std::vector<ProgramTopic>& produces = order_events, const std::vector<ProgramTopic>& consumes = no_topics,
                         const std::vector<ExternalMessagingSystem>& available = every_system) {
        try {
            std::ignore = load(produces, consumes, available);
        } catch (const pubsub_itc_fw::ConfigurationException& exception) {
            return exception.what();
        }
        return "";
    }

    // Checks that making one change to a good configuration gives exactly one problem.
    void expect_one_problem(const std::string& before, const std::string& after, const std::string& problem) {
        const std::string good = text_;
        replace(before, after);
        EXPECT_EQ(problems(), problem);
        text_ = good;
    }

    std::string directory_;
    std::string certificates_;
    std::string text_;
    pubsub_itc_fw::TomlConfiguration toml_;
};

TEST_F(ExternalMessagingConfigurationLoaderTest, EverySettingOfAKafkaProducerIsRead) {
    const ExternalMessagingConfiguration configuration = load();
    EXPECT_EQ(configuration.system, ExternalMessagingSystem::Kafka);
    EXPECT_FALSE(configuration.consumer.has_value());
    if (!configuration.producer.has_value()) {
        FAIL() << "configuration.producer has no value";
    }
    EXPECT_EQ(configuration.producer->producer_identity, "oar");
    EXPECT_EQ(configuration.producer->topics, (std::vector<std::string>{"order_events"}));
    EXPECT_EQ(configuration.producer->confirmation_timeout, std::chrono::seconds(30));
    EXPECT_EQ(configuration.producer->retry_delay, std::chrono::milliseconds(500));
    EXPECT_EQ(configuration.producer->cannot_store_alarm_after, std::chrono::seconds(60));
    EXPECT_EQ(configuration.producer->unconfirmed_high_watermark, 50'000);
    EXPECT_EQ(configuration.producer->unconfirmed_low_watermark, 25'000);
    if (!configuration.kafka.has_value()) {
        FAIL() << "configuration.kafka has no value";
    }
    EXPECT_EQ(configuration.kafka->bootstrap_servers, (std::vector<std::string>{"kafka1:9093", "[::1]:9094"}));
    EXPECT_EQ(configuration.kafka->topic_prefix, "prod.venue.");
    EXPECT_EQ(configuration.kafka->trusted_certificates_file, certificates_);
    EXPECT_EQ(configuration.kafka->authentication, KafkaAuthentication::ScramSha512);
    EXPECT_EQ(configuration.kafka->username, "oar_user");
    EXPECT_EQ(configuration.kafka->password, password);
    EXPECT_TRUE(configuration.kafka->compress_events);
    EXPECT_EQ(configuration.kafka->registry.url, "https://registry:8443");
    EXPECT_EQ(configuration.kafka->registry.username, "registry_user");
    EXPECT_EQ(configuration.kafka->registry.password, password);
    EXPECT_EQ(configuration.kafka->registry.startup_check_timeout, std::chrono::seconds(5));
    ASSERT_EQ(configuration.kafka->schemas.size(), 1U);
    EXPECT_EQ(configuration.kafka->schemas[0].message_type, "OrderEvent");
    EXPECT_EQ(configuration.kafka->schemas[0].version, 3);
    EXPECT_EQ(configuration.kafka->schemas[0].registry_id, 17);
    EXPECT_EQ(toml_.present_on_purpose(), (std::vector<std::string>{"external_messaging.pulsar: system is kafka"}));
}

TEST_F(ExternalMessagingConfigurationLoaderTest, TheTestSystemNeedsNoConnectionAndLeavesTheOthersAlone) {
    replace("system = \"kafka\"", "system = \"test\"");
    const ExternalMessagingConfiguration configuration = load();
    EXPECT_EQ(configuration.system, ExternalMessagingSystem::Test);
    EXPECT_TRUE(configuration.producer.has_value());
    EXPECT_FALSE(configuration.kafka.has_value());
    EXPECT_EQ(toml_.present_on_purpose(), (std::vector<std::string>{"external_messaging.kafka: system is test", "external_messaging.pulsar: system is test"}));
}

TEST_F(ExternalMessagingConfigurationLoaderTest, ASystemNotBuiltInIsRefusedSayingWhichAre) {
    EXPECT_EQ(problems(order_events, no_topics, {ExternalMessagingSystem::Test}),
              "external_messaging.system: 'kafka' is not built into this program, which has: test");
    replace("system = \"kafka\"", "system = \"pulsar\"");
    EXPECT_EQ(problems(), "external_messaging.system: 'pulsar' is not built into this program, which has: test, kafka");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, AKeyThatNothingReadsIsRefused) {
    expect_one_problem("compress_events = true", "compress_events = true\nlinger_ms = 5", "external_messaging.kafka.linger_ms: unknown key");
    expect_one_problem("registry_id = 17", "registry_id = 17\nsubject = \"x\"", "external_messaging.kafka.schemas[0].subject: unknown key");
    // The settings of the kind of authentication that was not chosen have no effect either.
    expect_one_problem("compress_events = true", "compress_events = true\nclient_key_file = \"x\"", "external_messaging.kafka.client_key_file: unknown key");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, EveryProblemIsReportedTogether) {
    replace("retry_delay", "retry_dellay");
    replace("\"kafka1:9093\"", "\"kafka1\"");
    replace("version = 3", "version = 2");
    EXPECT_EQ(problems(), "required key 'external_messaging.retry_delay' not found in configuration\n"
                          "external_messaging.kafka.bootstrap_servers: 'kafka1' is not of the form host:port\n"
                          "external_messaging.kafka.schemas[0].version: is 2, but this program writes version 3 of OrderEvent. "
                          "The configuration is from another release's deployment\n"
                          "external_messaging.retry_dellay: unknown key");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, AValueThatMakesNoSenseIsRefused) {
    expect_one_problem("producer_identity = \"oar\"", "producer_identity = \"\"", "external_messaging.producer_identity: must not be empty");
    expect_one_problem("\"30s\"", "\"0s\"", "external_messaging.confirmation_timeout: must be more than zero");
    expect_one_problem("= 25000", "= 50000", "external_messaging.unconfirmed_low_watermark: 50000 is not below unconfirmed_high_watermark, which is 50000");
    expect_one_problem("= 25000", "= 0", "external_messaging.unconfirmed_low_watermark: must be more than zero, and is 0");
    expect_one_problem(
        "= 50000", "= 100000",
        "external_messaging.unconfirmed_high_watermark: 100000 is not below 100000, the most unconfirmed events the Kafka client library may hold");
    expect_one_problem("\"scram_sha_512\"", "\"plain\"",
                       std::string("external_messaging.kafka.authentication: 'plain' is not one of: scram_sha_512, tls_certificate") + and_kerberos);
    expect_one_problem("https://registry", "http://registry", "external_messaging.kafka.registry.url: 'http://registry:8443' does not begin with https://");
    expect_one_problem("registry_id = 17", "registry_id = 0", "external_messaging.kafka.schemas[0].registry_id: must be more than zero, and is 0");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, AMalformedServerAddressIsRefused) {
    for (const std::string& address :
         std::vector<std::string>{"kafka1", ":9093", "kafka1:", "kafka1:0", "kafka1:65536", "kafka1:90x", "::1:9093", "kafka1:9093,kafka2:9093", "a b:1"}) {
        expect_one_problem("kafka1:9093", address, "external_messaging.kafka.bootstrap_servers: '" + address + "' is not of the form host:port");
    }
    expect_one_problem(R"(["kafka1:9093", "[::1]:9094"])", "[]", "external_messaging.kafka.bootstrap_servers: lists no server");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, AFileOrPasswordThatIsNotThereIsRefused) {
    expect_one_problem(certificates_, directory_ + "/absent.pem",
                       "external_messaging.kafka.trusted_certificates_file: there is no file '" + directory_ + "/absent.pem'");
    expect_one_problem("EXTERNAL_MESSAGING_TEST_PASSWORD", "EXTERNAL_MESSAGING_ABSENT",
                       "external_messaging.kafka.password_environment_variable: the environment variable 'EXTERNAL_MESSAGING_ABSENT' is not set");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, TheTopicsMustBeThoseTheProgramPublishesTo) {
    expect_one_problem(R"(["order_events"])", R"(["order_events", "order_event"])",
                       "external_messaging.producer_topics: 'order_event' is not a topic this program was built to use");
    expect_one_problem(R"(["order_events"])", R"(["order_events", "order_events"])",
                       "external_messaging.producer_topics: 'order_events' is listed more than once");
    expect_one_problem("[\"order_events\"]", "[]", "external_messaging.producer_topics: 'order_events' is not listed, and this program publishes to it");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, EachMessageTypeWrittenNeedsOneSchemaEntry) {
    const std::string entry = "[[external_messaging.kafka.schemas]]\nmessage = \"OrderEvent\"\nversion = 3\nregistry_id = 17\n";
    expect_one_problem(entry, "", "external_messaging.kafka.schemas: there is no entry for 'OrderEvent', which this program writes");
    expect_one_problem(entry, entry + entry, "external_messaging.kafka.schemas[1].message: there is more than one entry for 'OrderEvent'");
    expect_one_problem(entry, entry + "[[external_messaging.kafka.schemas]]\nmessage = \"TradeEvent\"\nversion = 1\nregistry_id = 18\n",
                       "external_messaging.kafka.schemas[1].message: this program does not write 'TradeEvent'");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, ACertificateCanBeUsedInsteadOfAPassword) {
    replace("authentication = \"scram_sha_512\"\nusername = \"oar_user\"\npassword_environment_variable = \"EXTERNAL_MESSAGING_TEST_PASSWORD\"",
            "authentication = \"tls_certificate\"\nclient_certificate_file = \"" + certificates_ + "\"\nclient_key_file = \"" + certificates_ + "\"");
    const ExternalMessagingConfiguration configuration = load();
    if (!configuration.kafka.has_value()) {
        FAIL() << "the configuration holds no Kafka settings";
    }
    EXPECT_EQ(configuration.kafka->authentication, KafkaAuthentication::TlsCertificate);
    EXPECT_EQ(configuration.kafka->client_certificate_file, certificates_);
    EXPECT_EQ(configuration.kafka->client_key_file, certificates_);
}

#ifdef EXTERNAL_MESSAGING_HAS_KERBEROS
TEST_F(ExternalMessagingConfigurationLoaderTest, KerberosCanBeUsedInsteadOfAPassword) {
    ASSERT_EQ(::setenv("KRB5CCNAME", "FILE:tickets", 1), 0);
    replace("authentication = \"scram_sha_512\"\nusername = \"oar_user\"\npassword_environment_variable = \"EXTERNAL_MESSAGING_TEST_PASSWORD\"",
            "authentication = \"kerberos\"\nkerberos_principal = \"oar/host-1@VENUE\"\nkerberos_keytab_file = \"" + certificates_ +
                "\"\nkerberos_renewal_interval = \"60s\"");
    const ExternalMessagingConfiguration configuration = load();
    EXPECT_EQ(configuration.kafka->authentication, KafkaAuthentication::Kerberos);
    EXPECT_EQ(configuration.kafka->kerberos_principal, "oar/host-1@VENUE");
    EXPECT_EQ(configuration.kafka->kerberos_keytab_file, certificates_);
    EXPECT_EQ(configuration.kafka->kerberos_renewal_interval, std::chrono::seconds(60));

    for (const std::string& name : std::vector<std::string>{"oar; date", "oar$(date)", "oar`date`", "oar|date", "oar date", "-c"}) {
        expect_one_problem("oar/host-1@VENUE", name,
                           "external_messaging.kafka.kerberos_principal: '" + name + "' may hold only letters, digits and . _ - / @, and may not begin with -");
    }
    expect_one_problem("kerberos_renewal_interval = \"60s\"", "kerberos_renewal_interval = \"25h\"",
                       "external_messaging.kafka.kerberos_renewal_interval: must be at most 24 hours");
    const std::string oddly_named = directory_ + "/$(date)";
    std::ofstream(oddly_named) << "a key";
    expect_one_problem("kerberos_keytab_file = \"" + certificates_, "kerberos_keytab_file = \"" + oddly_named,
                       "external_messaging.kafka.kerberos_keytab_file: '" + oddly_named + "' holds a character that has a meaning to the shell");
    ASSERT_EQ(::unsetenv("KRB5CCNAME"), 0);
    EXPECT_THROW(load(), pubsub_itc_fw::ConfigurationException);
}
#else
TEST_F(ExternalMessagingConfigurationLoaderTest, KerberosIsRefusedByABuildWithoutIt) {
    expect_one_problem("\"scram_sha_512\"", "\"kerberos\"",
                       "external_messaging.kafka.authentication: 'kerberos' is not one of: scram_sha_512, tls_certificate");
}
#endif

TEST_F(ExternalMessagingConfigurationLoaderTest, AProgramThatConsumesHasSettingsOfItsOwn) {
    text_ = "[external_messaging]\nsystem = \"test\"\nconsumer_topics = [\"order_events\"]\nconsumer_name = \"checker\"\n"
            "start_when_no_saved_position = \"newest\"\n";
    const ExternalMessagingConfiguration configuration = load(no_topics, order_events);
    EXPECT_FALSE(configuration.producer.has_value());
    if (!configuration.consumer.has_value()) {
        FAIL() << "configuration.consumer has no value";
    }
    EXPECT_EQ(configuration.consumer->topics, (std::vector<std::string>{"order_events"}));
    EXPECT_EQ(configuration.consumer->consumer_name, "checker");
    EXPECT_EQ(configuration.consumer->start_when_no_saved_position, ConsumerStart::Newest);

    replace("\"newest\"", "\"latest\"");
    EXPECT_EQ(problems(no_topics, order_events), "external_messaging.start_when_no_saved_position: 'latest' is not one of: oldest, newest");
    replace("\"latest\"", "\"oldest\"");
    replace("[\"order_events\"]", "[]");
    EXPECT_EQ(problems(no_topics, order_events), "external_messaging.consumer_topics: lists no topic");
}

TEST_F(ExternalMessagingConfigurationLoaderTest, TheDescriptionShowsEverySettingButNoPassword) {
    std::string description;
    for (const std::string& line : load().describe()) {
        description += line + "\n";
    }
    for (const std::string& expected :
         std::vector<std::string>{"system = kafka", "producer_identity = oar", "kafka.bootstrap_servers = kafka1:9093, [::1]:9094", "kafka password = ********",
                                  "kafka registry password = ********", "kafka schema OrderEvent version 3 has registry_id 17"}) {
        EXPECT_NE(description.find(expected), std::string::npos) << expected << " is not in:\n" << description;
    }
    EXPECT_EQ(description.find(password), std::string::npos) << description;
}

} // namespaces
