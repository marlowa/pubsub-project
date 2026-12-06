// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingConfigurationLoader.hpp>
#include <pubsub_itc_fw/MetricsConfigurationLoader.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include <scram_crypto/ScramCrypto.hpp>

#include <ThrottleLimits.hpp>

#include "AuthenticationServiceConfigurationLoader.hpp"

namespace authentication_service {

namespace {

std::vector<uint8_t> hex_decode(std::string_view hex, std::string_view field_name) {
    if (hex.size() % 2 != 0) {
        throw pubsub_itc_fw::ConfigurationException(fmt::format("credentials: {} has odd-length hex string ({})", field_name, hex.size()));
    }
    std::vector<uint8_t> result;
    result.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        auto nybble = [&](char c) -> uint8_t {
            if (c >= '0' && c <= '9') {
                return static_cast<uint8_t>(c - '0');
            }
            if (c >= 'a' && c <= 'f') {
                return static_cast<uint8_t>(c - 'a' + 10);
            }
            if (c >= 'A' && c <= 'F') {
                return static_cast<uint8_t>(c - 'A' + 10);
            }
            throw pubsub_itc_fw::ConfigurationException(fmt::format("credentials: {} contains invalid hex character '{}'", field_name, c));
        };
        result.push_back(static_cast<uint8_t>((nybble(hex[i]) << 4) | nybble(hex[i + 1])));
    }
    return result;
}

/**
 * @brief Reads one optional gateway instance number from a credential entry.
 *
 * Absent is not an error and is returned as an empty optional: it is how "this member is
 * not pinned to that role" is expressed, and there is no in-band number that could carry
 * it, instances being numbered from 1. A present value must be a real instance, so 0 and
 * negatives are rejected here rather than travelling to a gateway that would compare them
 * against its own instance id and simply never match.
 */
std::optional<int16_t> load_gateway_instance(const pubsub_itc_fw::TomlConfiguration& cred_toml, size_t index, const char* key) {
    int32_t instance = 0;
    const auto [present, error] = cred_toml.get_required(fmt::format("credential[{}].{}", index, key), instance);
    if (!present) {
        return std::nullopt;
    }
    if (instance < 1 || instance > INT16_MAX) {
        throw pubsub_itc_fw::ConfigurationException(
            fmt::format("credentials: credential[{}].{} must be between 1 and {}, got {}", index, key, INT16_MAX, instance));
    }
    return static_cast<int16_t>(instance);
}

/**
 * @brief Reads one of a credential's throttle limits.
 *
 * The export always writes all three. A credentials file written by hand may leave one out, and
 * an absent limit is read as zero, no limit, which is also the database column's default. A
 * present value outside 0 to ThrottleLimits::max_permitted_per_second is refused here, rather
 * than travelling to a gateway that would refuse the logon it arrived with.
 */
int32_t load_throttle_limit(const pubsub_itc_fw::TomlConfiguration& cred_toml, size_t index, const char* key) {
    int32_t limit = 0;
    const auto [present, error] = cred_toml.get_required(fmt::format("credential[{}].{}", index, key), limit);
    if (!present) {
        return 0;
    }
    if (limit < 0 || limit > fix_common::ThrottleLimits::max_permitted_per_second) {
        throw pubsub_itc_fw::ConfigurationException(fmt::format("credentials: credential[{}].{} must be between 0 and {}, got {}", index, key,
                                                                fix_common::ThrottleLimits::max_permitted_per_second, limit));
    }
    return limit;
}

void load_credentials(const std::string& credentials_file, std::unordered_map<std::string, scram_crypto::ScramCredential>& credentials,
                      std::unordered_map<std::string, AuthenticationServiceConfiguration::SessionPolicy>& session_policies) {
    pubsub_itc_fw::TomlConfiguration cred_toml;
    auto [ok, error] = cred_toml.load_file(credentials_file);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: failed to load credentials file '" + credentials_file +
                                                    "': " + error);
    }

    const size_t count = cred_toml.array_size("credential");
    for (size_t i = 0; i < count; ++i) {
        std::string comp_id;
        std::string stored_key_hex;
        std::string server_key_hex;
        std::string salt_hex;
        int32_t iterations = 0;

        cred_toml.get_required_except(fmt::format("credential[{}].comp_id", i), comp_id);
        cred_toml.get_required_except(fmt::format("credential[{}].stored_key", i), stored_key_hex);
        cred_toml.get_required_except(fmt::format("credential[{}].server_key", i), server_key_hex);
        cred_toml.get_required_except(fmt::format("credential[{}].salt", i), salt_hex);
        cred_toml.get_required_except(fmt::format("credential[{}].iterations", i), iterations);

        scram_crypto::ScramCredential cred;
        cred.stored_key = hex_decode(stored_key_hex, fmt::format("credential[{}].stored_key", i));
        cred.server_key = hex_decode(server_key_hex, fmt::format("credential[{}].server_key", i));
        cred.salt = hex_decode(salt_hex, fmt::format("credential[{}].salt", i));
        cred.iterations = iterations;

        if (cred.stored_key.size() != 32) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("credentials: credential[{}].stored_key must be 64 hex chars (32 bytes), got {} chars", i, stored_key_hex.size()));
        }
        if (cred.server_key.size() != 32) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("credentials: credential[{}].server_key must be 64 hex chars (32 bytes), got {} chars", i, server_key_hex.size()));
        }
        if (cred.salt.size() != 16) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("credentials: credential[{}].salt must be 32 hex chars (16 bytes), got {} chars", i, salt_hex.size()));
        }

        credentials[comp_id] = std::move(cred);

        // Cancel-on-disconnect, per comp id. Both keys are optional and an absent one means
        // this member expressed no preference, so the gateway's own default applies --
        // which is why get_required's success flag is read rather than letting it throw.
        // Writing a default in here would erase the distinction between "said nothing" and
        // "asked for today's default value", and the two diverge the moment an operator
        // changes the gateway setting.
        AuthenticationServiceConfiguration::SessionPolicy policy;

        bool cancel_enabled = true;
        const auto [has_enabled, enabled_error] = cred_toml.get_required(fmt::format("credential[{}].cancel_on_disconnect_enabled", i), cancel_enabled);
        if (has_enabled) {
            policy.cancel_on_disconnect_enabled = cancel_enabled;
        }

        std::chrono::seconds grace_period{0};
        const auto [has_grace, grace_error] = cred_toml.get_required(fmt::format("credential[{}].cancel_on_disconnect_grace_period", i), grace_period);
        if (has_grace) {
            if (grace_period.count() < 0) {
                throw pubsub_itc_fw::ConfigurationException(
                    fmt::format("credentials: credential[{}].cancel_on_disconnect_grace_period must not be negative, got {}s", i, grace_period.count()));
            }
            policy.cancel_on_disconnect_grace_period_seconds = static_cast<int32_t>(grace_period.count());
        }

        // Gateway session provisioning, per comp id, and optional for the same reason: an
        // absent primary means this member is not pinned and may log on to any instance.
        // Instances are numbered from 1, so there is no value that could stand in for
        // "unpinned" -- which is why absence has to carry it.
        policy.primary_gateway_instance = load_gateway_instance(cred_toml, i, "primary_gateway_instance");
        policy.backup_gateway_instance = load_gateway_instance(cred_toml, i, "backup_gateway_instance");

        // A backup that is not the backup of anything, and a backup that is its own
        // primary, are both provisioning mistakes rather than states a gateway could act
        // on. The database rejects them too; this catches a hand-edited credentials file,
        // which is the one path that does not go through the database.
        if (policy.backup_gateway_instance.has_value() && !policy.primary_gateway_instance.has_value()) {
            throw pubsub_itc_fw::ConfigurationException(fmt::format("credentials: credential[{}].backup_gateway_instance needs a primary_gateway_instance; "
                                                                    "pin a comp id to a single instance by setting the primary alone",
                                                                    i));
        }
        if (policy.backup_gateway_instance.has_value() && *policy.backup_gateway_instance == *policy.primary_gateway_instance) {
            throw pubsub_itc_fw::ConfigurationException(
                fmt::format("credentials: credential[{}].backup_gateway_instance must differ from primary_gateway_instance, both were {}", i,
                            *policy.primary_gateway_instance));
        }

        policy.max_place_per_second = load_throttle_limit(cred_toml, i, "max_place_per_second");
        policy.max_amend_per_second = load_throttle_limit(cred_toml, i, "max_amend_per_second");
        policy.max_cancel_per_second = load_throttle_limit(cred_toml, i, "max_cancel_per_second");

        if (policy.cancel_on_disconnect_enabled.has_value() || policy.cancel_on_disconnect_grace_period_seconds.has_value() ||
            policy.primary_gateway_instance.has_value() || policy.max_place_per_second != 0 || policy.max_amend_per_second != 0 ||
            policy.max_cancel_per_second != 0) {
            session_policies[comp_id] = policy;
        }
    }
}

} // un-named namespace

AuthenticationServiceConfiguration AuthenticationServiceConfigurationLoader::load(const pubsub_itc_fw::TomlConfiguration& toml, const std::string& file_path) {
    AuthenticationServiceConfiguration config;

    config.rolling_logfile_configuration = pubsub_itc_fw::LoggingConfigurationLoader::load(toml);

    toml.get_required_except("network.listen_host", config.listen_host);

    int32_t listen_port = 0;
    toml.get_required_except("network.listen_port", listen_port);
    if (listen_port < 1 || listen_port > 65'535) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: network.listen_port must be in [1, 65535], got " +
                                                    std::to_string(listen_port));
    }
    config.listen_port = static_cast<uint16_t>(listen_port);

    toml.get_required_except("network.connection_inactivity_limit", config.connection_inactivity_limit);
    if (config.connection_inactivity_limit < std::chrono::seconds{1}) {
        throw pubsub_itc_fw::ConfigurationException(
            fmt::format("AuthenticationServiceConfigurationLoader: network.connection_inactivity_limit must be at least 1s, got {}s",
                        config.connection_inactivity_limit.count()));
    }

    std::string applog_level_str;
    std::string syslog_level_str;
    toml.get_required_except("logging.applog_level", applog_level_str);
    toml.get_required_except("logging.syslog_level", syslog_level_str);
    if (!pubsub_itc_fw::FwLogLevel::from_string(applog_level_str, config.applog_level)) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: logging.applog_level '" + applog_level_str +
                                                    "' is not a recognised log level");
    }
    if (!pubsub_itc_fw::FwLogLevel::from_string(syslog_level_str, config.syslog_level)) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: logging.syslog_level '" + syslog_level_str +
                                                    "' is not a recognised log level");
    }

    toml.get_required_except("reactor.cpu_pinning_enabled", config.cpu_pinning_enabled);
    toml.get_required_except("reactor.cpu_pinning_reserve_cpu0", config.cpu_pinning_reserve_cpu0);
    // Mandatory only when pinning is on: without both paths the CpuRegistry
    // cannot coordinate with the other processes on this machine.
    if (config.cpu_pinning_enabled) {
        toml.get_required_except("reactor.cpu_registry_shm_path", config.cpu_registry_shm_path);
        toml.get_required_except("reactor.cpu_registry_lock_file", config.cpu_registry_lock_file);
        toml.get_required_except("reactor.cpu_layout_file", config.cpu_layout_file);
        toml.get_required_except("reactor.cpu_layout_component", config.cpu_layout_component);

        config.metrics_configuration = pubsub_itc_fw::MetricsConfigurationLoader::load(toml);
    }
    toml.get_required_except("reactor.connect_retry_warning_interval", config.connect_retry_warning_interval);

    toml.get_required_except("event_queue_pool.objects_per_slab", config.event_queue_pool_objects_per_slab);
    toml.get_required_except("event_queue_pool.initial_slabs", config.event_queue_pool_initial_slabs);
    if (config.event_queue_pool_objects_per_slab < 1) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: event_queue_pool.objects_per_slab must be >= 1, got " +
                                                    std::to_string(config.event_queue_pool_objects_per_slab));
    }
    if (config.event_queue_pool_initial_slabs < 1) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: event_queue_pool.initial_slabs must be >= 1, got " +
                                                    std::to_string(config.event_queue_pool_initial_slabs));
    }

    toml.get_required_except("command_queue_pool.objects_per_slab", config.command_queue_pool_objects_per_slab);
    toml.get_required_except("command_queue_pool.initial_slabs", config.command_queue_pool_initial_slabs);
    if (config.command_queue_pool_objects_per_slab < 1) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: command_queue_pool.objects_per_slab must be >= 1, got " +
                                                    std::to_string(config.command_queue_pool_objects_per_slab));
    }
    if (config.command_queue_pool_initial_slabs < 1) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: command_queue_pool.initial_slabs must be >= 1, got " +
                                                    std::to_string(config.command_queue_pool_initial_slabs));
    }

    toml.get_required_except("credentials_file", config.credentials_file);

    auto resolve_path_relative_to_config = [&](std::string& path) {
        if (!path.empty()) {
            const std::filesystem::path p{path};
            if (p.is_relative()) {
                path = (std::filesystem::path{file_path}.parent_path() / p).string();
            }
        }
    };

    resolve_path_relative_to_config(config.credentials_file);

    int32_t admin_listen_port = 0;
    toml.get_required_except("admin.listen_port", admin_listen_port);
    if (admin_listen_port < 1 || admin_listen_port > 65'535) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: admin.listen_port must be in [1, 65535], got " +
                                                    std::to_string(admin_listen_port));
    }
    config.admin_listen_port = static_cast<uint16_t>(admin_listen_port);

    toml.get_required_except("admin.tls_certificate_path", config.admin_tls_certificate_path);
    toml.get_required_except("admin.tls_private_key_path", config.admin_tls_private_key_path);
    // These two are optional: an absent one keeps the default in AuthenticationServiceConfiguration.
    if (toml.has_key("admin.tls_ca_path")) {
        toml.get_required_except("admin.tls_ca_path", config.admin_tls_ca_path);
    }
    if (toml.has_key("admin.tls_require_client_certificate")) {
        toml.get_required_except("admin.tls_require_client_certificate", config.admin_tls_require_client_certificate);
    }

    resolve_path_relative_to_config(config.admin_tls_certificate_path);
    resolve_path_relative_to_config(config.admin_tls_private_key_path);
    resolve_path_relative_to_config(config.admin_tls_ca_path);

    config.technical_events = pubsub_itc_fw::TechnicalEventsSubscription::load(toml, "AuthenticationServiceConfigurationLoader");
    toml.get_required_except("end_of_day.last_state_file", config.last_state_file);

    load_credentials(config.credentials_file, config.credentials, config.session_policies);

    return config;
}

std::tuple<AuthenticationServiceConfiguration, std::unique_ptr<pubsub_itc_fw::QuillLogger>>
AuthenticationServiceConfigurationLoader::load_and_init_logging(const std::string& file_path, const std::string& log_file_path) {
    pubsub_itc_fw::TomlConfiguration toml;

    auto [ok, error] = toml.load_file(file_path);
    if (!ok) {
        throw pubsub_itc_fw::ConfigurationException("AuthenticationServiceConfigurationLoader: failed to load '" + file_path + "': " + error);
    }

    AuthenticationServiceConfiguration config = load(toml, file_path);

    auto logger =
        std::make_unique<pubsub_itc_fw::QuillLogger>(log_file_path, pubsub_itc_fw::FileOpenMode{pubsub_itc_fw::FileOpenMode::Truncate},
                                                     pubsub_itc_fw::FwLogLevel::Info, pubsub_itc_fw::FwLogLevel::Info, config.rolling_logfile_configuration);

    return std::make_tuple(std::move(config), std::move(logger));
}

} // namespaces
