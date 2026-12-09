#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include "OrderFieldChecks.hpp"
#include "OrderFieldLimits.hpp"

namespace fix_common {

namespace order_field_limits_loader_detail {

/// Reads the whole number at @p section.@p name, which must be at least @p least, into @p value.
inline void read_limit(const pubsub_itc_fw::TomlConfiguration& toml, std::string_view loader_name, std::string_view section, std::string_view name,
                       int64_t least, size_t& value) {
    const std::string key = std::string(section) + "." + std::string(name);
    int64_t configured = 0;
    toml.get_required_except(key, configured);
    if (configured < least) {
        throw pubsub_itc_fw::ConfigurationException(std::string(loader_name) + ": " + key + " must be at least " + std::to_string(least) + ", got " +
                                                    std::to_string(configured));
    }
    value = static_cast<size_t>(configured);
}

} // namespaces

/**
 * @brief Reads a gateway's limits on the fields and groups of an order from @p section of its configuration, and refuses
 *        limits that would let through an order too large for the venue to carry (largest_order_problem).
 *
 * The FIX gateway keeps them in [fix_limits] and the binary gateway in [order_limits], with the same names in both. A
 * length must be at least 1. A number of group entries may be 0, which refuses any order that has the group.
 *
 * @param[in] toml                 The gateway's configuration.
 * @param[in] loader_name          The loader's name, which begins each error message.
 * @param[in] section              The section the limits are in.
 * @param[in] max_symbol_length    The gateway's configured limit on Symbol, already read.
 * @param[in] max_order_qty_length The gateway's configured limit on OrderQty, already read.
 * @return The limits.
 * @throws pubsub_itc_fw::ConfigurationException if a limit is missing or out of range, or the limits together allow too
 *         large an order.
 */
[[nodiscard]] inline OrderFieldLimits load_order_field_limits(const pubsub_itc_fw::TomlConfiguration& toml, std::string_view loader_name,
                                                              std::string_view section, size_t max_symbol_length, size_t max_order_qty_length) {
    using order_field_limits_loader_detail::read_limit;
    OrderFieldLimits limits;
    read_limit(toml, loader_name, section, "max_security_id_length", 1, limits.max_security_id_length);
    read_limit(toml, loader_name, section, "max_security_id_source_length", 1, limits.max_security_id_source_length);
    read_limit(toml, loader_name, section, "max_account_length", 1, limits.max_account_length);
    read_limit(toml, loader_name, section, "max_ex_destination_length", 1, limits.max_ex_destination_length);
    read_limit(toml, loader_name, section, "max_exec_inst_length", 1, limits.max_exec_inst_length);
    read_limit(toml, loader_name, section, "max_text_length", 1, limits.max_text_length);
    read_limit(toml, loader_name, section, "max_party_id_length", 1, limits.max_party_id_length);
    read_limit(toml, loader_name, section, "max_party_sub_id_length", 1, limits.max_party_sub_id_length);
    read_limit(toml, loader_name, section, "max_underlying_security_id_length", 1, limits.max_underlying_security_id_length);
    read_limit(toml, loader_name, section, "max_party_entries", 0, limits.max_party_entries);
    read_limit(toml, loader_name, section, "max_party_sub_id_entries", 0, limits.max_party_sub_id_entries);
    read_limit(toml, loader_name, section, "max_underlying_entries", 0, limits.max_underlying_entries);
    const std::string problem = largest_order_problem(limits, max_symbol_length, max_order_qty_length);
    if (!problem.empty()) {
        throw pubsub_itc_fw::ConfigurationException(std::string(loader_name) + ": the limits in [" + std::string(section) + "] are refused: " + problem);
    }
    return limits;
}

} // namespaces
