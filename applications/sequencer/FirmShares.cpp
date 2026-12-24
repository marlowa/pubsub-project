// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FirmShares.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <tsl/robin_map.h>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <leader_follower.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

namespace sequencer {

namespace {

// Room kept for comp ids the file does not name, so that adding one rarely moves the firms already held.
constexpr size_t room_for_comp_ids_not_named = 1024;

// The smallest count at or above @p numerator / @p denominator of @p share.
int64_t at_least_part_of(int64_t share, int64_t numerator, int64_t denominator) {
    return (share * numerator + denominator - 1) / denominator;
}

} // namespaces

FirmShares::FirmShares(int64_t default_share, pubsub_itc_fw::QuillLogger& logger) : default_share_(default_share), logger_(logger) {
    if (default_share <= 0) {
        throw pubsub_itc_fw::PreconditionAssertion("FirmShares: the default share must be positive", __FILE__, __LINE__);
    }
}

std::tuple<bool, std::string> FirmShares::load(const std::string& path) {
    pubsub_itc_fw::TomlConfiguration toml;
    const auto [ok, error] = toml.load_file(path);
    if (!ok) {
        return {false, fmt::format("cannot read {}: {}", path, error)};
    }
    std::vector<Firm> firms;
    std::unordered_map<std::string, size_t> index_of_firm;
    const size_t firm_entries = toml.array_size("firm");
    firms.reserve(firm_entries + room_for_comp_ids_not_named);
    for (size_t entry = 0; entry < firm_entries; ++entry) {
        Firm firm;
        const auto [has_id, id_error] = toml.get_required(fmt::format("firm[{}].firm_id", entry), firm.firm_id);
        if (!has_id) {
            return {false, fmt::format("{}: firm[{}]: {}", path, entry, id_error)};
        }
        firm.share = default_share_;
        const std::string share_key = fmt::format("firm[{}].most_new_orders_in_a_day", entry);
        if (toml.has_key(share_key)) {
            const auto [has_share, share_error] = toml.get_required(share_key, firm.share);
            if (!has_share || firm.share <= 0) {
                return {false, fmt::format("{}: firm {} has a share that is not a positive number{}", path, firm.firm_id,
                                           has_share ? std::string() : ": " + share_error)};
            }
        }
        if (!index_of_firm.emplace(firm.firm_id, firms.size()).second) {
            return {false, fmt::format("{}: firm {} is named twice", path, firm.firm_id)};
        }
        firms.push_back(std::move(firm));
    }
    tsl::robin_map<std::string, size_t, TransparentHash, TransparentEqual> firm_of_comp_id;
    const size_t comp_id_entries = toml.array_size("comp_id");
    firm_of_comp_id.reserve(comp_id_entries + room_for_comp_ids_not_named);
    for (size_t entry = 0; entry < comp_id_entries; ++entry) {
        std::string comp_id;
        std::string firm_id;
        const auto [has_comp_id, comp_id_error] = toml.get_required(fmt::format("comp_id[{}].comp_id", entry), comp_id);
        const auto [has_firm, firm_error] = toml.get_required(fmt::format("comp_id[{}].firm_id", entry), firm_id);
        if (!has_comp_id || !has_firm) {
            return {false, fmt::format("{}: comp_id[{}]: {}", path, entry, has_comp_id ? firm_error : comp_id_error)};
        }
        const auto firm = index_of_firm.find(firm_id);
        if (firm == index_of_firm.end()) {
            return {false, fmt::format("{}: comp id {} belongs to firm {}, which the file does not name", path, comp_id, firm_id)};
        }
        firm_of_comp_id.emplace(std::move(comp_id), firm->second);
    }
    firms_ = std::move(firms);
    firms_listed_ = firms_.size();
    firm_of_comp_id_ = std::move(firm_of_comp_id);
    return {true, std::string()};
}

int64_t FirmShares::total_of_shares() const {
    int64_t total = 0;
    for (size_t index = 0; index < firms_listed_; ++index) {
        total += firms_[index].share;
    }
    return total;
}

std::optional<int64_t> FirmShares::share_of(std::string_view firm_id) const {
    for (size_t index = 0; index < firms_listed_; ++index) {
        if (firms_[index].firm_id == firm_id) {
            return firms_[index].share;
        }
    }
    return std::nullopt;
}

bool FirmShares::change_share(std::string_view firm_id, int64_t share) {
    for (size_t index = 0; index < firms_listed_; ++index) {
        if (firms_[index].firm_id == firm_id) {
            firms_[index].share = share;
            return true;
        }
    }
    return false;
}

std::string FirmShares::largest_firms(size_t count) const {
    std::vector<size_t> order(firms_.size());
    for (size_t index = 0; index < order.size(); ++index) {
        order[index] = index;
    }
    const size_t shown = std::min(count, order.size());
    std::partial_sort(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(shown), order.end(), [this](size_t left, size_t right) {
        return firms_[left].placed > firms_[right].placed || (firms_[left].placed == firms_[right].placed && firms_[left].firm_id < firms_[right].firm_id);
    });
    std::string text;
    for (size_t position = 0; position < shown; ++position) {
        const Firm& firm = firms_[order[position]];
        text += fmt::format("{}{} {}", position == 0 ? "" : ", ", firm.firm_id, firm.placed);
    }
    return text;
}

bool FirmShares::at_share(std::string_view comp_id) const {
    const auto found = firm_of_comp_id_.find(comp_id);
    if (found == firm_of_comp_id_.end()) {
        // A comp id the file does not name has placed nothing yet, or it would have a firm of its own by now.
        return false;
    }
    const Firm& firm = firms_[found->second];
    return firm.placed >= firm.share;
}

FirmShares::Noted FirmShares::note_new_order(std::string_view comp_id) {
    Firm& firm = firms_[firm_index_of(comp_id)];
    const int64_t before = firm.placed;
    ++firm.placed;
    Noted noted;
    noted.firm_id = firm.firm_id;
    noted.placed = firm.placed;
    noted.share = firm.share;
    const auto reached = [before, after = firm.placed](int64_t threshold) { return before < threshold && after >= threshold; };
    noted.reached_three_quarters = reached(at_least_part_of(firm.share, 3, 4));
    noted.reached_nine_tenths = reached(at_least_part_of(firm.share, 9, 10));
    noted.reached_share = reached(firm.share);
    return noted;
}

void FirmShares::fill_record(std::vector<pubsub_itc_fw_app::FirmShareEntry>& firms, std::vector<pubsub_itc_fw_app::CompIdFirmEntry>& comp_ids) const {
    firms.clear();
    comp_ids.clear();
    for (size_t index = 0; index < firms_listed_; ++index) {
        firms.push_back(pubsub_itc_fw_app::FirmShareEntry{firms_[index].firm_id, firms_[index].share});
    }
    for (const auto& [comp_id, index] : firm_of_comp_id_) {
        if (index < firms_listed_) {
            comp_ids.push_back(pubsub_itc_fw_app::CompIdFirmEntry{comp_id, firms_[index].firm_id});
        }
    }
}

void FirmShares::take_from_wal(const pubsub_itc_fw_app::FirmSharesForTheDayView& record) {
    // How many each firm has placed so far, and each comp id that counted as a firm of its own.
    std::unordered_map<std::string, int64_t> placed_by_firm;
    std::unordered_map<std::string, int64_t> placed_by_own_comp_id;
    for (size_t index = 0; index < firms_.size(); ++index) {
        (index < firms_listed_ ? placed_by_firm : placed_by_own_comp_id)[firms_[index].firm_id] += firms_[index].placed;
    }
    std::vector<Firm> firms;
    firms.reserve(record.firms.size + room_for_comp_ids_not_named);
    std::unordered_map<std::string, size_t> index_of_firm;
    for (const pubsub_itc_fw_app::FirmShareEntryView& entry : record.firms) {
        const std::string firm_id(entry.firm_id);
        const auto placed = placed_by_firm.find(firm_id);
        index_of_firm.emplace(firm_id, firms.size());
        firms.push_back(Firm{firm_id, entry.share, placed == placed_by_firm.end() ? 0 : placed->second});
    }
    const size_t firms_listed = firms.size();
    tsl::robin_map<std::string, size_t, TransparentHash, TransparentEqual> firm_of_comp_id;
    firm_of_comp_id.reserve(record.comp_ids.size + room_for_comp_ids_not_named);
    for (const pubsub_itc_fw_app::CompIdFirmEntryView& entry : record.comp_ids) {
        const auto firm = index_of_firm.find(std::string(entry.firm_id));
        if (firm == index_of_firm.end()) {
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                       "FirmShares: the day's record of firms' shares gives comp id {} the firm {}, which it does not name -- the comp id counts as a "
                       "firm of its own",
                       entry.comp_id, entry.firm_id);
            continue;
        }
        const std::string comp_id(entry.comp_id);
        // A comp id that counted as a firm of its own: its orders so far now count with its firm.
        const auto own = placed_by_own_comp_id.find(comp_id);
        if (own != placed_by_own_comp_id.end()) {
            firms[firm->second].placed += own->second;
            placed_by_own_comp_id.erase(own);
        }
        firm_of_comp_id.emplace(comp_id, firm->second);
    }
    // Comp ids the record does not name keep counting as firms of their own, with what they have placed.
    for (const auto& [comp_id, placed] : placed_by_own_comp_id) {
        firm_of_comp_id.emplace(comp_id, firms.size());
        firms.push_back(Firm{comp_id, default_share_, placed});
    }
    firms_ = std::move(firms);
    firms_listed_ = firms_listed;
    firm_of_comp_id_ = std::move(firm_of_comp_id);
}

size_t FirmShares::firm_index_of(std::string_view comp_id) {
    const auto found = firm_of_comp_id_.find(comp_id);
    if (found != firm_of_comp_id_.end()) {
        return found->second;
    }
    // A comp id the file does not name: the authentication service accepted it, so its credential was written after the
    // file, or by hand. It counts as a firm of its own, with the default share, and the shares checked at start did not
    // include it.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
               "FirmShares: comp id {} is not named in the file of firms' shares, so it counts as a firm of its own with the default share of {} "
               "new orders a day, which the check of the shares at start did not include. Export the credentials again to name its firm",
               comp_id, default_share_);
    const size_t index = firms_.size();
    firms_.push_back(Firm{std::string(comp_id), default_share_, 0});
    firm_of_comp_id_.emplace(std::string(comp_id), index);
    return index;
}

} // namespaces
