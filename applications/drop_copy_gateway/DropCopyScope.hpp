#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

#include <fmt/format.h>
#include <tsl/robin_set.h>

#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include "DropCopyConfiguration.hpp"

namespace drop_copy_gateway {

/**
 * @brief Which comp ids' reports each drop copy session receives.
 *
 * A session receives the reports of every comp id of each firm it names, and of each comp id it names, whatever its firm
 * (docs/venue/drop_copy.md, section 6). A report's comp id is the comp id the gateway authenticated when the member's
 * session logged on, carried on the report's record; nothing the member fills in itself decides who receives a copy.
 *
 * The firm of each comp id comes from the file db/export_credentials.py writes with --firm-shares-file, the same file
 * the sequencer reads each firm's share from. A comp id that file does not name belongs to no firm, so it is copied only
 * to a session that names it.
 */
class DropCopyScope {
  public:
    /**
     * @brief Reads each comp id's firm from the firm file: its [[comp_id]] entries, each with a comp_id and a firm_id.
     *
     * @param[in]  path            The file.
     * @param[out] firm_of_comp_id Each comp id the file names, with its firm.
     * @return Whether the file was read, and what was wrong if it was not.
     */
    [[nodiscard]] static std::tuple<bool, std::string> read_firm_file(const std::string& path, std::unordered_map<std::string, std::string>& firm_of_comp_id) {
        pubsub_itc_fw::TomlConfiguration toml;
        const auto [ok, error] = toml.load_file(path);
        if (!ok) {
            return {false, fmt::format("cannot read {}: {}", path, error)};
        }
        firm_of_comp_id.clear();
        const size_t entries = toml.array_size("comp_id");
        for (size_t entry = 0; entry < entries; ++entry) {
            std::string comp_id;
            std::string firm_id;
            const auto [has_comp_id, comp_id_error] = toml.get_required(fmt::format("comp_id[{}].comp_id", entry), comp_id);
            const auto [has_firm, firm_error] = toml.get_required(fmt::format("comp_id[{}].firm_id", entry), firm_id);
            if (!has_comp_id || !has_firm) {
                return {false, fmt::format("{}: comp_id[{}]: {}", path, entry, has_comp_id ? firm_error : comp_id_error)};
            }
            firm_of_comp_id[comp_id] = firm_id;
        }
        return {true, std::string()};
    }

    /**
     * @brief Works out the comp ids each session receives.
     *
     * @param[in] sessions        The drop copy sessions, in the order the configuration lists them.
     * @param[in] firm_of_comp_id Each comp id's firm, from read_firm_file().
     */
    DropCopyScope(const std::vector<DropCopySessionConfiguration>& sessions, const std::unordered_map<std::string, std::string>& firm_of_comp_id) {
        comp_ids_of_session_.resize(sessions.size());
        for (size_t index = 0; index < sessions.size(); ++index) {
            const DropCopySessionConfiguration& session = sessions[index];
            CompIdSet& comp_ids = comp_ids_of_session_[index];
            for (const std::string& comp_id : session.comp_ids) {
                comp_ids.insert(comp_id);
            }
            for (const auto& [comp_id, firm_id] : firm_of_comp_id) {
                for (const std::string& firm : session.firms) {
                    if (firm == firm_id) {
                        comp_ids.insert(comp_id);
                    }
                }
            }
        }
    }

    /// Whether the session at @p session_index receives the reports of @p comp_id.
    [[nodiscard]] bool receives(size_t session_index, std::string_view comp_id) const {
        const CompIdSet& comp_ids = comp_ids_of_session_.at(session_index);
        return comp_ids.find(comp_id) != comp_ids.end();
    }

    /// How many comp ids' reports the session at @p session_index receives.
    [[nodiscard]] size_t comp_id_count(size_t session_index) const {
        return comp_ids_of_session_.at(session_index).size();
    }

  private:
    // Lets a set of strings be searched with a string_view, so that looking up a record's comp id copies nothing.
    struct TransparentHash {
        using is_transparent = void;
        size_t operator()(std::string_view text) const {
            return std::hash<std::string_view>{}(text);
        }
    };
    struct TransparentEqual {
        using is_transparent = void;
        bool operator()(std::string_view left, std::string_view right) const {
            return left == right;
        }
    };
    using CompIdSet = tsl::robin_set<std::string, TransparentHash, TransparentEqual>;

    std::vector<CompIdSet> comp_ids_of_session_;
};

} // namespaces
