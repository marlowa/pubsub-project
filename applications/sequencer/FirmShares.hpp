#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <tsl/robin_map.h>

#include <leader_follower.hpp>

#include <pubsub_itc_fw/QuillLogger.hpp>

namespace sequencer {

/**
 * @brief Each firm's share of the record of command identifiers, and how many new orders each has placed today
 *        (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
 *
 * A firm's share is the most new orders its comp ids together may place in one trading day. The leading sequencer
 * refuses a firm's further new orders once it has placed its share, while every other firm trades on, and the shares
 * add up to no more than the record holds, so that no member, and no group of members, can fill the record.
 *
 * The shares, and the firm of each comp id, are read from the file db/export_credentials.py writes (load()). A firm the
 * file gives no share of its own has the default. A comp id the file does not name counts as a firm of its own, with
 * the default share, the first time one of its orders is noted; the comp ids are few, so that addition is rare.
 *
 * Each new order is counted as its record is noted, however the instance came to hold it (VenueStateFromTheWal), so a
 * sequencer that starts or takes the lead during the day knows each firm's count.
 *
 * One thread, the sequencer's, calls every member function.
 */
class FirmShares {
  public:
    /// What noting one new order did to its firm's count.
    struct Noted {
        /// The firm, as the file names it; for a comp id the file does not name, the comp id itself.
        std::string_view firm_id;
        /// How many new orders the firm has placed today, this one included.
        int64_t placed{0};
        /// The firm's share.
        int64_t share{0};
        /// Whether this order took the firm to three quarters of its share.
        bool reached_three_quarters{false};
        /// Whether this order took the firm to nine tenths of its share.
        bool reached_nine_tenths{false};
        /// Whether this order took the firm to its share, so that its further new orders are refused.
        bool reached_share{false};
    };

    /// @param[in] default_share The share of a firm with none of its own; positive.
    /// @param[in] logger        Where a comp id that the file does not name is reported, once each.
    FirmShares(int64_t default_share, pubsub_itc_fw::QuillLogger& logger);

    /**
     * @brief Reads each firm's share and each comp id's firm from @p path, replacing anything read before.
     * @param[in] path The file db/export_credentials.py writes with --firm-shares-file.
     * @return Whether it was read, and if not, why.
     */
    [[nodiscard]] std::tuple<bool, std::string> load(const std::string& path);

    /// The shares of the firms the file names, each at its own share or the default, added up.
    [[nodiscard]] int64_t total_of_shares() const;

    /// How many firms are known: those the file names, and the comp ids noted that it does not.
    [[nodiscard]] size_t firm_count() const {
        return firms_.size();
    }

    /// The share of the firm @p firm_id, if it is one the file or the day's record names.
    [[nodiscard]] std::optional<int64_t> share_of(std::string_view firm_id) const;

    /**
     * @brief Changes the share of the firm @p firm_id to @p share, keeping what it has placed.
     * @param[in] firm_id The firm, as the file or the day's record names it.
     * @param[in] share   Its new share; positive.
     * @return Whether the firm is one this holds.
     */
    bool change_share(std::string_view firm_id, int64_t share);

    /**
     * @brief The @p count firms that have placed the most new orders today, most first, each with how many, for a warning
     *        that the record of command identifiers is filling: such as "CAM 1200, TEST 900".
     */
    [[nodiscard]] std::string largest_firms(size_t count) const;

    /// Whether the firm of @p comp_id has placed its share today, so that its further new orders are refused.
    [[nodiscard]] bool at_share(std::string_view comp_id) const;

    /// Counts a new order from @p comp_id, written to the WAL, against its firm; or a refused cancel whose order may be sent
    /// another, which counts as one (docs/availability/another_cancel_after_a_refusal.md).
    Noted note_new_order(std::string_view comp_id);

    /**
     * @brief Fills the lists of the day's FirmSharesForTheDay record: each firm the file names with its share, and each
     *        comp id it names with its firm.
     * @param[out] firms    Each firm and its share; views into this object, valid until it next changes.
     * @param[out] comp_ids Each comp id and its firm; likewise.
     */
    void fill_record(std::vector<pubsub_itc_fw_app::FirmShareEntry>& firms, std::vector<pubsub_itc_fw_app::CompIdFirmEntry>& comp_ids) const;

    /**
     * @brief Takes each firm's share and each comp id's firm from the day's record in the WAL, in place of the file's,
     *        keeping how many new orders each firm has placed.
     *
     * A comp id that had counted as a firm of its own and that the record names is counted with its firm from now on, its
     * orders so far added to that firm's count.
     *
     * @param[in] record The FirmSharesForTheDay record, decoded.
     */
    void take_from_wal(const pubsub_itc_fw_app::FirmSharesForTheDayView& record);

  private:
    struct Firm {
        std::string firm_id;
        int64_t share{0};
        int64_t placed{0};
    };

    // So that a comp id can be looked up by string_view without making a std::string of it on the thread that sequences
    // orders.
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

    // The index in firms_ of @p comp_id's firm, adding a firm of its own when the file does not name it.
    size_t firm_index_of(std::string_view comp_id);

    int64_t default_share_;
    pubsub_itc_fw::QuillLogger& logger_;
    std::vector<Firm> firms_;
    // How many of firms_ the file names; those after are comp ids it does not name.
    size_t firms_listed_{0};
    tsl::robin_map<std::string, size_t, TransparentHash, TransparentEqual> firm_of_comp_id_;
};

} // namespaces
