// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>

#include "DropCopyConfiguration.hpp"
#include "DropCopyConfigurationLoader.hpp"

namespace drop_copy_gateway {

namespace {

// Everything the loader requires apart from the sessions, with high availability on, so that each test below varies
// only the [[session]] tables.
constexpr const char* required_sections = R"(
[network]
listen_host = "127.0.0.1"
listen_port = 11300
raw_buffer_capacity = 1048576

[ha]
enabled = true

[authentication_service]
host           = "127.0.0.1"
port           = 11301
secondary_host = "127.0.0.1"
secondary_port = 11302

[publishers]
primary_host   = "127.0.0.1"
primary_port   = 11303
secondary_host = "127.0.0.1"
secondary_port = 11304

[fix_session]
sender_comp_id = "VENUE"

[timeouts]
logon_timeout                     = "30s"
scram_auth_timeout                = "10s"
authentication_heartbeat_interval = "30s"

[numbering]
directory = "var/drop_copy_gateway"

[scope]
firm_file = "etc/firm_shares.toml"

[falling_behind]
limit_records = 10000

[logging]
applog_level = "info"
syslog_level = "critical"

[reactor]
cpu_pinning_enabled = false
cpu_pinning_reserve_cpu0 = true
connect_retry_warning_interval = "15m"

[technical_events]
primary_host   = "127.0.0.1"
primary_port   = 11046
secondary_host = ""
secondary_port = 0

[end_of_day]
last_state_file = "run/drop_copy_gateway_a.last_state"

[event_queue_pool]
objects_per_slab = 64
initial_slabs    = 1

[command_queue_pool]
objects_per_slab = 64
initial_slabs    = 1

[metrics]
enabled     = false
application = "venue"
component   = "drop_copy_gateway"
listen_host = "127.0.0.1"
listen_port = 0
)";

// The directory the tests of this file write their files in, removed when the program ends.
class TestDirectory {
  public:
    ~TestDirectory() {
        pubsub_itc_fw::tests_common::remove_scratch_directory(path_);
    }
    TestDirectory() : path_(pubsub_itc_fw::tests_common::make_scratch_directory("drop_copy_configuration")) {}
    TestDirectory(const TestDirectory&) = delete;
    TestDirectory& operator=(const TestDirectory&) = delete;

    [[nodiscard]] const std::string& path() const {
        return path_;
    }

  private:
    std::string path_;
};

const std::string& test_directory() {
    static const TestDirectory directory;
    return directory.path();
}

// The file of sessions the tests name in [scope].
std::string sessions_file() {
    return test_directory() + "/sessions.toml";
}

// Loads a configuration whose [scope] names a file of sessions holding @p session_tables, or, when @p write_sessions is
// WriteSessions::No, a file of sessions that does not exist.
enum class WriteSessions : uint8_t { Yes, No };
DropCopyConfiguration load_with_sessions(const std::string& session_tables, WriteSessions write_sessions = WriteSessions::Yes) {
    const std::string path = test_directory() + "/drop_copy_gateway.toml";
    {
        // The file of sessions is named in [scope], straight after the firm file, not at the end of the text, which would
        // put it in the last table.
        std::string text = required_sections;
        const std::string firm_file_line = "firm_file = \"etc/firm_shares.toml\"\n";
        text.insert(text.find(firm_file_line) + firm_file_line.size(), "sessions_file = \"" + sessions_file() + "\"\n");
        std::ofstream file(path);
        file << text;
    }
    std::error_code not_there; // the file need not exist
    std::filesystem::remove(sessions_file(), not_there);
    if (write_sessions == WriteSessions::Yes) {
        std::ofstream file(sessions_file());
        file << session_tables;
    }
    return DropCopyConfigurationLoader::load(path);
}

// The message of the ConfigurationException that loading @p session_tables throws, or empty if it does not throw.
std::string refusal_for(const std::string& session_tables, WriteSessions write_sessions = WriteSessions::Yes) {
    try {
        static_cast<void>(load_with_sessions(session_tables, write_sessions));
    } catch (const pubsub_itc_fw::ConfigurationException& ex) {
        return ex.what();
    }
    return {};
}

} // namespaces

TEST(DropCopyConfigurationLoaderTest, ReadsEverySessionWithItsFirmsAndCompIds) {
    const DropCopyConfiguration config = load_with_sessions(R"(
[[session]]
comp_id  = "DROPCOPY_A"
firms    = ["FIRM_A"]
comp_ids = []

[[session]]
comp_id  = "DROPCOPY_B"
firms    = []
comp_ids = ["MEMBER3", "MEMBER4"]
)");
    ASSERT_EQ(config.sessions.size(), 2U);
    EXPECT_EQ(config.sessions[0].comp_id, "DROPCOPY_A");
    EXPECT_EQ(config.sessions[0].firms, std::vector<std::string>{"FIRM_A"});
    EXPECT_TRUE(config.sessions[0].comp_ids.empty());
    EXPECT_EQ(config.sessions[1].comp_ids, (std::vector<std::string>{"MEMBER3", "MEMBER4"}));
    EXPECT_EQ(config.publisher_secondary_port, 11'304);
    EXPECT_EQ(config.sender_comp_id, "VENUE");
    EXPECT_EQ(config.topic_name, "execution_reports");
    EXPECT_EQ(config.falling_behind_limit_records, 10'000);
}

TEST(DropCopyConfigurationLoaderTest, ASessionConfiguredTwiceIsRefused) {
    const std::string refusal = refusal_for(R"(
[[session]]
comp_id  = "DROPCOPY_A"
firms    = ["FIRM_A"]
comp_ids = []

[[session]]
comp_id  = "DROPCOPY_A"
firms    = ["FIRM_B"]
comp_ids = []
)");
    EXPECT_NE(refusal.find("configured twice"), std::string::npos) << refusal;
}

TEST(DropCopyConfigurationLoaderTest, AMissingFileOfSessionsIsRefused) {
    const std::string refusal = refusal_for("", WriteSessions::No);
    EXPECT_NE(refusal.find("failed to load the file of drop copy sessions"), std::string::npos) << refusal;
}

TEST(DropCopyConfigurationLoaderTest, AFileThatSaysItHasNoSessionsGivesNoSessions) {
    const DropCopyConfiguration config = load_with_sessions("# no drop copy session is enabled\nsession = []\n");
    EXPECT_TRUE(config.sessions.empty());
}

TEST(DropCopyConfigurationLoaderTest, AFileOfSessionsThatDoesNotSayWhetherItHasAnyIsRefused) {
    const std::string refusal = refusal_for("# no drop copy session is enabled\n");
    EXPECT_NE(refusal.find("'session' not found"), std::string::npos) << refusal;
}

TEST(DropCopyConfigurationLoaderTest, ASessionNamingNothingIsRefused) {
    const std::string refusal = refusal_for(R"(
[[session]]
comp_id  = "DROPCOPY_A"
firms    = []
comp_ids = []
)");
    EXPECT_NE(refusal.find("names no firm and no comp id"), std::string::npos) << refusal;
}

// Both lists are required, empty or not: a list left out would leave nothing in the file to show that the session
// receives no reports by that means.
TEST(DropCopyConfigurationLoaderTest, ASessionThatLeavesOutAListIsRefused) {
    const std::string refusal = refusal_for(R"(
[[session]]
comp_id = "DROPCOPY_A"
firms   = ["FIRM_A"]
)");
    EXPECT_NE(refusal.find("session[0].comp_ids"), std::string::npos) << refusal;
}

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST(DropCopyConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        const std::string path = test_directory() + "/drop_copy_gateway.toml";
        std::ofstream(path) << written;
        std::ofstream(sessions_file()) << "session = []\n";
        return DropCopyConfigurationLoader::load(path).settings_not_used;
    };
    const std::string text = pubsub_itc_fw::tests_common::with_pinning(
        pubsub_itc_fw::tests_common::with_setting(required_sections, {"scope", "sessions_file", "\"" + sessions_file() + "\""}));
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
    pubsub_itc_fw::tests_common::check_not_used_when(
        load_text, text, {"ha", "enabled", "false"},
        {"authentication_service.secondary_host", "authentication_service.secondary_port", "publishers.secondary_host", "publishers.secondary_port"});
}

TEST(DropCopyConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [](const std::string& written) {
        const std::string path = test_directory() + "/drop_copy_gateway.toml";
        std::ofstream(path) << written;
        std::ofstream(sessions_file()) << "session = []\n";
        return DropCopyConfigurationLoader::load(path).settings_not_used;
    };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(
        load_text, pubsub_itc_fw::tests_common::with_pinning(
                       pubsub_itc_fw::tests_common::with_setting(required_sections, {"scope", "sessions_file", "\"" + sessions_file() + "\""})));
}

TEST(DropCopyConfigurationLoaderTest, AMisspeltSettingOfASessionIsRefusedNamingItsFile) {
    const std::string refusal = refusal_for("[[session]]\ncomp_id = \"DROPCOPY1\"\nfirms = [\"TEST\"]\ncomp_ids = []\ncompids = []\n");
    EXPECT_NE(refusal.find(sessions_file() + ": settings that nothing reads"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("session[0].compids"), std::string::npos) << refusal;
}

} // namespaces
