// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>
#include <pubsub_itc_fw/tests_common/SettingsNotUsedChecks.hpp>
#include <scram_crypto/ScramCrypto.hpp>

#include "AuthenticationServiceConfiguration.hpp"
#include "AuthenticationServiceConfigurationLoader.hpp"

namespace authentication_service::tests {

namespace {

// Everything the loader requires, as in applications/authentication_service/authentication_service_a.toml with the
// dev environment's values, except pinning, which is off so that no CPU layout file is needed. Each test changes one
// thing, so nothing else can be the reason it fails.
const std::string network_section = R"(
[network]
listen_host = "127.0.0.1"
listen_port = 11070
)";

const std::string inactivity_limit = "connection_inactivity_limit = \"600s\"\n";

const std::string remaining_sections = R"(
[admin]
listen_port                    = 11072
tls_certificate_path           = "admin.crt"
tls_private_key_path           = "admin.key"
tls_ca_path                    = "operator_ca.crt"

[logging]
applog_level     = "info"
syslog_level     = "critical"
mode             = "none"
max_file_size    = 10240000
max_backup_files = 10

[reactor]
cpu_pinning_enabled            = false
cpu_pinning_reserve_cpu0       = true
connect_retry_warning_interval = "15m"

[event_queue_pool]
objects_per_slab = 64
initial_slabs    = 1

[command_queue_pool]
objects_per_slab = 64
initial_slabs    = 1
[technical_events]
primary_host = "127.0.0.1"
primary_port = 11046
secondary_host = ""
secondary_port = 0

[end_of_day]
last_state_file = "/run/venue/authentication_service_a.last_state"

[metrics]
enabled     = true
application = "venue"
component   = "authentication_service_a"
listen_host = "127.0.0.1"
listen_port = 0
)";

const std::string stored_key_hex(64, 'a');
const std::string server_key_hex(64, 'b');
const std::string salt_hex(32, 'c');

/// One credential entry for comp_id with only its SCRAM settings, followed by the keys given.
std::string scram_only_credential(const std::string& comp_id, const std::string& keys) {
    return "[[credential]]\ncomp_id = \"" + comp_id + "\"\nstored_key = \"" + stored_key_hex + "\"\nserver_key = \"" + server_key_hex + "\"\nsalt = \"" +
           salt_hex + "\"\niterations = 4096\n" + keys + "\n";
}

/// The settings every credential must give besides its SCRAM ones: orders cancelled when a session is lost, no throttle
/// limit, and no gateway the comp id may log on to.
const std::vector<std::pair<std::string, std::string>> required_credential_settings = {{"cancel_on_disconnect_enabled", "true"},
                                                                                       {"max_place_per_second", "0"},
                                                                                       {"max_amend_per_second", "0"},
                                                                                       {"max_cancel_per_second", "0"},
                                                                                       {"gateway_types", "[]"}};

/// One complete credential entry for comp_id: the extra keys given, then each required setting they do not give.
std::string credential(const std::string& comp_id, const std::string& extra_keys = "") {
    std::string keys = extra_keys;
    for (const auto& [name, value] : required_credential_settings) {
        if (extra_keys.find(name + " =") == std::string::npos) {
            keys.append(name).append(" = ").append(value).append("\n");
        }
    }
    return scram_only_credential(comp_id, keys);
}

// The administrators' authority line of remaining_sections replaced by replacement, which may be empty to leave it out.
std::string with_authority_line(const std::string& replacement) {
    std::string text = "credentials_file = \"credentials.toml\"\n" + network_section + inactivity_limit + remaining_sections;
    const std::string authority_line = "tls_ca_path                    = \"operator_ca.crt\"\n";
    text.replace(text.find(authority_line), authority_line.size(), replacement);
    return text;
}

class AuthenticationServiceConfigurationLoaderTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("authentication_service_configuration");
    }
    void TearDown() override {
        pubsub_itc_fw::tests_common::remove_scratch_directory(directory_);
    }

    /// Writes credentials.toml beside the configuration, then loads a configuration made of the given parts.
    // NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- each is a different section of a file, named at every call
    AuthenticationServiceConfiguration load(const std::string& credentials_content, const std::string& network = network_section + inactivity_limit,
                                            const std::string& first_lines = "credentials_file = \"credentials.toml\"\n") {
        std::ofstream(directory_ + "/credentials.toml") << credentials_content;
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(first_lines + network + remaining_sections);
        EXPECT_TRUE(ok) << error;
        return AuthenticationServiceConfigurationLoader::load(toml, directory_ + "/authentication_service_a.toml");
    }

    std::string directory_;
};

} // namespaces

TEST_F(AuthenticationServiceConfigurationLoaderTest, ReadsTheListenerAndTheInactivityLimit) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1"));
    EXPECT_EQ(config.listen_host, "127.0.0.1");
    EXPECT_EQ(config.listen_port, 11'070);
    EXPECT_EQ(config.admin_listen_port, 11'072);
    EXPECT_EQ(config.connection_inactivity_limit, std::chrono::seconds(600));
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ReadsTheMetricsSettingsWithPinningOff) {
    const auto config = load(credential("MEMBER1"));
    EXPECT_FALSE(config.cpu_pinning_enabled);
    EXPECT_TRUE(config.metrics_configuration.enabled);
    EXPECT_EQ(config.metrics_configuration.application, "venue");
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ReadsAnInactivityLimitGivenInMinutes) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1"), network_section + "connection_inactivity_limit = \"5m\"\n");
    EXPECT_EQ(config.connection_inactivity_limit, std::chrono::seconds(300));
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAConfigurationWithNoInactivityLimit) {
    EXPECT_THROW(load(credential("MEMBER1"), network_section), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAnInactivityLimitBelowOneSecond) {
    EXPECT_THROW(load(credential("MEMBER1"), network_section + "connection_inactivity_limit = \"0s\"\n"), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, TakesTheCredentialsFileRelativeToTheConfiguration) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1"));
    EXPECT_EQ(config.credentials_file, directory_ + "/credentials.toml");
    EXPECT_EQ(config.admin_tls_certificate_path, directory_ + "/admin.crt");
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, TakesTheAdministratorsAuthorityRelativeToTheConfiguration) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1"));
    EXPECT_EQ(config.admin_tls_ca_path, directory_ + "/operator_ca.crt");
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAConfigurationWithoutTheAdministratorsAuthority) {
    std::ofstream(directory_ + "/credentials.toml") << credential("MEMBER1");
    for (const std::string& replacement : {std::string{}, std::string{"tls_ca_path = \"\"\n"}}) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(with_authority_line(replacement));
        ASSERT_TRUE(ok) << error;
        EXPECT_THROW(static_cast<void>(AuthenticationServiceConfigurationLoader::load(toml, directory_ + "/authentication_service_a.toml")),
                     pubsub_itc_fw::ConfigurationException)
            << "accepted with the authority line '" << replacement << "'";
    }
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesASettingThatWouldMakeTheClientCertificateOptional) {
    std::ofstream(directory_ + "/credentials.toml") << credential("MEMBER1");
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string(with_authority_line("tls_ca_path = \"operator_ca.crt\"\ntls_require_client_certificate = false\n"));
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(static_cast<void>(AuthenticationServiceConfigurationLoader::load(toml, directory_ + "/authentication_service_a.toml")),
                 pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ReadsEachCredential) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1") + credential("MEMBER2"));
    ASSERT_EQ(config.credentials.size(), 2U);
    const scram_crypto::ScramCredential& member = config.credentials.at("MEMBER1");
    EXPECT_EQ(member.iterations, 4096);
    EXPECT_EQ(member.stored_key.size(), 32U);
    EXPECT_EQ(member.stored_key[0], 0xAA);
    EXPECT_EQ(member.server_key[0], 0xBB);
    EXPECT_EQ(member.salt.size(), 16U);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ACredentialWithNoGracePeriodOfItsOwnHasNone) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1"));
    const AuthenticationServiceConfiguration::SessionPolicy& policy = config.session_policies.at("MEMBER1");
    EXPECT_EQ(policy.cancel_on_disconnect_enabled, true);
    EXPECT_FALSE(policy.cancel_on_disconnect_grace_period_seconds.has_value());
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ReadsACredentialsProvisioning) {
    const AuthenticationServiceConfiguration config =
        load(credential("MEMBER1", "cancel_on_disconnect_enabled = false\ncancel_on_disconnect_grace_period = \"45s\"\n"
                                   "max_place_per_second = 100\nmax_amend_per_second = 50\nmax_cancel_per_second = 200\n"
                                   "gateway_types = [\"order\", \"drop_copy\"]\n"));
    const AuthenticationServiceConfiguration::SessionPolicy& policy = config.session_policies.at("MEMBER1");
    EXPECT_EQ(policy.cancel_on_disconnect_enabled, false);
    EXPECT_EQ(policy.cancel_on_disconnect_grace_period_seconds, 45);
    EXPECT_EQ(policy.max_place_per_second, 100);
    EXPECT_EQ(policy.max_amend_per_second, 50);
    EXPECT_EQ(policy.max_cancel_per_second, 200);
    EXPECT_EQ(policy.gateway_types, (std::vector<std::string>{"order", "drop_copy"}));
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ACredentialWithAnEmptyListOfGatewayTypesMayLogOnNowhere) {
    const AuthenticationServiceConfiguration config = load(credential("MEMBER1", "max_place_per_second = 10\n"));
    EXPECT_TRUE(config.session_policies.at("MEMBER1").gateway_types.empty());
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, ACredentialThatLeavesOutARequiredSettingIsRefused) {
    for (const auto& [left_out, unused_value] : required_credential_settings) {
        std::string keys;
        for (const auto& [name, value] : required_credential_settings) {
            if (name != left_out) {
                keys.append(name).append(" = ").append(value).append("\n");
            }
        }
        EXPECT_THROW(load(scram_only_credential("MEMBER1", keys)), pubsub_itc_fw::ConfigurationException) << "accepted without " << left_out;
    }
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAnEmptyGatewayTypeName) {
    EXPECT_THROW(load(credential("MEMBER1", "gateway_types = [\"\"]\n")), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAThrottleLimitAboveTheMostPermitted) {
    EXPECT_THROW(load(credential("MEMBER1", "max_place_per_second = 100001\n")), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesANegativeGracePeriod) {
    EXPECT_THROW(load(credential("MEMBER1", "cancel_on_disconnect_grace_period = \"-1s\"\n")), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAStoredKeyOfTheWrongLength) {
    std::string entry = credential("MEMBER1");
    entry.replace(entry.find(stored_key_hex), stored_key_hex.size(), std::string(62, 'a'));
    EXPECT_THROW(load(entry), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAKeyThatIsNotHexadecimal) {
    std::string entry = credential("MEMBER1");
    entry.replace(entry.find(server_key_hex), 2, "zz");
    EXPECT_THROW(load(entry), pubsub_itc_fw::ConfigurationException);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAMissingCredentialsFile) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_string("credentials_file = \"absent.toml\"\n" + network_section + inactivity_limit + remaining_sections);
    ASSERT_TRUE(ok) << error;
    EXPECT_THROW(AuthenticationServiceConfigurationLoader::load(toml, directory_ + "/authentication_service_a.toml"), pubsub_itc_fw::ConfigurationException);
}

// Every setting is either read or declared as having no effect while its switch is off, whichever way each switch is.
TEST_F(AuthenticationServiceConfigurationLoaderTest, ASettingWithNoEffectIsReportedAsNotUsed) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) {
        std::ofstream(directory_ + "/credentials.toml") << credential("MEMBER1");
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return AuthenticationServiceConfigurationLoader::load(toml, directory_ + "/authentication_service_a.toml").settings_not_used;
    };
    const std::string text =
        pubsub_itc_fw::tests_common::with_pinning("credentials_file = \"credentials.toml\"\n" + network_section + inactivity_limit + remaining_sections);
    pubsub_itc_fw::tests_common::check_not_used_when(load_text, text, {"reactor", "cpu_pinning_enabled", "false"},
                                                     pubsub_itc_fw::tests_common::settings_only_for_pinning);
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, AMisspeltSettingIsRefused) {
    const pubsub_itc_fw::tests_common::SettingsNotUsedLoader load_text = [this](const std::string& written) {
        std::ofstream(directory_ + "/credentials.toml") << credential("MEMBER1");
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_string(written);
        EXPECT_TRUE(ok) << error;
        return AuthenticationServiceConfigurationLoader::load(toml, directory_ + "/authentication_service_a.toml").settings_not_used;
    };
    pubsub_itc_fw::tests_common::check_misspelt_setting_is_refused(
        load_text,
        pubsub_itc_fw::tests_common::with_pinning("credentials_file = \"credentials.toml\"\n" + network_section + inactivity_limit + remaining_sections));
}

// A grace period the comp id does not have is left out, so a misspelt one would otherwise be taken for that.
TEST_F(AuthenticationServiceConfigurationLoaderTest, AMisspeltSettingOfACredentialIsRefusedNamingItsFile) {
    std::string refusal;
    try {
        static_cast<void>(load(credential("MEMBER1", "cancel_on_disconnect_grace_perod = \"5s\"\n")));
    } catch (const pubsub_itc_fw::ConfigurationException& exception) {
        refusal = exception.what();
    }
    EXPECT_NE(refusal.find("credentials.toml: settings that nothing reads"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("credential[0].cancel_on_disconnect_grace_perod"), std::string::npos) << refusal;
}

TEST_F(AuthenticationServiceConfigurationLoaderTest, RefusesAGracePeriodThatIsNotATime) {
    EXPECT_THROW(load(credential("MEMBER1", "cancel_on_disconnect_grace_period = 5\n")), pubsub_itc_fw::ConfigurationException);
}

} // namespaces
