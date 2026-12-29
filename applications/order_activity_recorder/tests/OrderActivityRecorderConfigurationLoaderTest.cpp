// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <external_messaging/ExternalMessagingSystem.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

#include "OrderActivityRecorderConfiguration.hpp"
#include "OrderActivityRecorderConfigurationLoader.hpp"

namespace order_activity_recorder {

class OrderActivityRecorderConfigurationLoaderTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("order_activity_recorder_configuration_test");
    }

    void TearDown() override {
        pubsub_itc_fw::tests_common::remove_scratch_directory(directory_);
    }

    void replace(const std::string& from, const std::string& to) {
        const size_t found = text_.find(from);
        ASSERT_NE(found, std::string::npos) << from;
        text_.replace(found, from.size(), to);
    }

    [[nodiscard]] OrderActivityRecorderConfiguration load() const {
        const std::string path = directory_ + "/order_activity_recorder.toml";
        std::ofstream(path) << text_;
        return OrderActivityRecorderConfigurationLoader::load(path);
    }

    // What the loader says is wrong, or nothing if it accepts the configuration.
    [[nodiscard]] std::string refusal() const {
        try {
            static_cast<void>(load());
        } catch (const pubsub_itc_fw::ConfigurationException& exception) {
            return exception.what();
        }
        return "";
    }

    void expect_refusal_naming(const std::string& text) const {
        EXPECT_NE(refusal().find(text), std::string::npos) << "the refusal was: " << refusal();
    }

    std::string directory_;
    std::string text_ = R"([ha]
enabled = true
instance_id = 2
role = "secondary"
arbiter_primary_host = "127.0.0.3"
arbiter_primary_port = 11308
arbiter_secondary_host = "127.0.0.4"
arbiter_secondary_port = 11309
peer_listen_host = "127.0.0.5"
peer_listen_port = 11310
peer_host = "127.0.0.6"
peer_port = 11311

[lease]
period_milliseconds = 4000
drift_allowance_milliseconds = 300
renewal_interval_milliseconds = 1100

[publishers]
primary_host = "127.0.0.1"
primary_port = 11303
secondary_host = "127.0.0.2"
secondary_port = 11304

[technical_events]
primary_host = "127.0.0.1"
primary_port = 11305
secondary_host = "127.0.0.2"
secondary_port = 11306

[external_messaging]
system = "test"
producer_identity = "venue-oar"
producer_topics = ["order_events"]
confirmation_timeout = "30s"
retry_delay = "500ms"
cannot_store_alarm_after = "60s"
unconfirmed_high_watermark = 50000
unconfirmed_low_watermark = 25000

[logging]
applog_level = "info"
syslog_level = "critical"

[metrics]
enabled = false
application = "pubsub"
component = "order_activity_recorder_a"
listen_host = "127.0.0.1"
listen_port = 11307

[reactor]
cpu_pinning_enabled = false
cpu_pinning_reserve_cpu0 = true
connect_retry_warning_interval = "15m"

[end_of_day]
wait = "90s"

[event_queue_pool]
objects_per_slab = 64
initial_slabs = 1

[command_queue_pool]
objects_per_slab = 32
initial_slabs = 2
)";
};

TEST_F(OrderActivityRecorderConfigurationLoaderTest, EverySettingIsRead) {
    const OrderActivityRecorderConfiguration config = load();
    EXPECT_TRUE(config.ha_enabled);
    EXPECT_EQ(config.instance_id, 2);
    EXPECT_EQ(config.ha_role, "secondary");
    EXPECT_EQ(config.arbiter_primary_host, "127.0.0.3");
    EXPECT_EQ(config.arbiter_primary_port, 11'308);
    EXPECT_EQ(config.arbiter_secondary_host, "127.0.0.4");
    EXPECT_EQ(config.arbiter_secondary_port, 11'309);
    EXPECT_EQ(config.peer_listen_host, "127.0.0.5");
    EXPECT_EQ(config.peer_listen_port, 11'310);
    EXPECT_EQ(config.peer_host, "127.0.0.6");
    EXPECT_EQ(config.peer_port, 11'311);
    EXPECT_EQ(config.lease.period, std::chrono::milliseconds(4000));
    EXPECT_EQ(config.lease.renewal_interval, std::chrono::milliseconds(1100));
    EXPECT_FALSE(config.test_events.enabled);
    EXPECT_EQ(config.publisher_primary_host, "127.0.0.1");
    EXPECT_EQ(config.publisher_primary_port, 11'303);
    EXPECT_EQ(config.publisher_secondary_host, "127.0.0.2");
    EXPECT_EQ(config.publisher_secondary_port, 11'304);
    EXPECT_EQ(config.technical_events.primary_port, 11'305);
    EXPECT_EQ(config.technical_events.secondary_port, 11'306);
    EXPECT_EQ(config.external_messaging.system, external_messaging::ExternalMessagingSystem::Test);
    if (!config.external_messaging.producer.has_value()) {
        FAIL() << "config.external_messaging.producer has no value";
    }
    EXPECT_EQ(config.external_messaging.producer->producer_identity, "venue-oar");
    EXPECT_EQ(config.external_messaging.producer->unconfirmed_high_watermark, 50'000);
    EXPECT_EQ(config.connect_retry_warning_interval, std::chrono::minutes(15));
    EXPECT_EQ(config.end_of_day_wait, std::chrono::seconds(90));
    EXPECT_EQ(config.event_queue_pool_objects_per_slab, 64);
    EXPECT_EQ(config.command_queue_pool_objects_per_slab, 32);
    EXPECT_EQ(config.command_queue_pool_initial_slabs, 2);
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, WithHighAvailabilityOffNoOtherInstancesAddressIsNeeded) {
    replace("enabled = true", "enabled = false");
    replace("secondary_host = \"127.0.0.2\"\nsecondary_port = 11304\n", "");
    replace("arbiter_primary_host = \"127.0.0.3\"\narbiter_primary_port = 11308\n", "");
    replace("peer_port = 11311\n", "");
    EXPECT_FALSE(load().ha_enabled);
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, WithMetricsOnTheBoundsOfTheConfirmationHistogramAreRead) {
    replace("[metrics]\nenabled = false\n", "[metrics]\nenabled = true\nevent_confirmation_buckets = [500000, 1000000, 30000000000]\n");
    EXPECT_EQ(load().event_confirmation_buckets, (std::vector<double>{500'000, 1'000'000, 30'000'000'000}));
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, WithMetricsOnTheBoundsOfTheConfirmationHistogramMustBeGiven) {
    replace("[metrics]\nenabled = false\n", "[metrics]\nenabled = true\n");
    expect_refusal_naming("metrics.event_confirmation_buckets");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, WithMetricsOffTheBoundsOfTheConfirmationHistogramAreNotNeeded) {
    EXPECT_TRUE(load().event_confirmation_buckets.empty());
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, AnInstanceThatIsNotOneOfAPairIsRefused) {
    replace("instance_id = 2", "instance_id = 3");
    expect_refusal_naming("ha.instance_id must be 1 or 2, got 3");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, ARoleThatDoesNotExistIsRefused) {
    replace("role = \"secondary\"", "role = \"spare\"");
    expect_refusal_naming("ha.role must be 'primary' or 'secondary', got 'spare'");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, APublisherThatCannotBeConnectedToIsRefused) {
    replace("primary_port = 11303", "primary_port = 65536");
    expect_refusal_naming("publishers.primary_port");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, WithNoPublisherOfTechnicalEventsItIsRefused) {
    replace("[technical_events]\nprimary_host = \"127.0.0.1\"", "[technical_events]\nprimary_host = \"\"");
    replace("secondary_host = \"127.0.0.2\"\nsecondary_port = 11306", "secondary_host = \"\"\nsecondary_port = 11306");
    expect_refusal_naming("[technical_events] names no publisher");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, LeavingOutTheTopicItPublishesToIsRefused) {
    replace("producer_topics = [\"order_events\"]", "producer_topics = []");
    expect_refusal_naming("order_events");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, ALogLevelThatDoesNotExistIsRefused) {
    replace("applog_level = \"info\"", "applog_level = \"loud\"");
    expect_refusal_naming("logging.applog_level 'loud'");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, NoTimeToFinishTheDayIsRefused) {
    replace("wait = \"90s\"", "wait = \"0s\"");
    expect_refusal_naming("end_of_day.wait must be more than nothing");
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, LeavingOutTheTimeToFinishTheDayIsRefused) {
    replace("[end_of_day]\nwait = \"90s\"\n", "");
    expect_refusal_naming("end_of_day.wait");
}

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST_F(OrderActivityRecorderConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) {
        text_ = written;
        return load().settings_not_used;
    };
    const std::string text = pubsub_itc_fw::tests_common::with_pinning(pubsub_itc_fw::tests_common::with_setting(
        pubsub_itc_fw::tests_common::with_setting(text_, {"metrics", "enabled", "true"}), {"metrics", "event_confirmation_buckets", "[1000, 2000]"}));
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"ha", "enabled", "false"},
                                                     {"ha.arbiter_primary_host", "ha.arbiter_primary_port", "ha.arbiter_secondary_host",
                                                      "ha.arbiter_secondary_port", "ha.peer_listen_host", "ha.peer_listen_port", "ha.peer_host", "ha.peer_port",
                                                      "lease", "publishers.secondary_host", "publishers.secondary_port"});
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"metrics", "enabled", "false"}, {"metrics.event_confirmation_buckets"});
}

TEST_F(OrderActivityRecorderConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) {
        text_ = written;
        return load().settings_not_used;
    };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(
        load_text,
        pubsub_itc_fw::tests_common::with_pinning(pubsub_itc_fw::tests_common::with_setting(
            pubsub_itc_fw::tests_common::with_setting(text_, {"metrics", "enabled", "true"}), {"metrics", "event_confirmation_buckets", "[1000, 2000]"})));
}

} // namespaces
