#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace sequencer {

/**
 * @brief Whether the disk holding a sequencer's WAL has room for the rest of the trading day
 *        (docs/bug_list.md, BUG-0048, item 4).
 *
 * The WAL is never trimmed: it is kept whole for the whole trading day, so a disk too small for a day's WAL fills part
 * way through the day. This says so while there is still time to act.
 *
 * **What the rest of the day needs.** The record of command identifiers has a fixed capacity, and trading halts before
 * it fills, so the commands the venue can still take today are its capacity less the commands it holds. Each of those
 * will cost the WAL about what each command recorded so far has cost: the WAL's bytes so far divided by the commands
 * recorded. That figure counts everything the WAL holds for a command, its execution reports included, so it needs no
 * fixed number of bytes for each order, and stays right when the set of messages sequenced for each order changes.
 *
 * Early in the day the WAL holds the start-of-day records and few commands, so the bytes for each command would be
 * overstated; nothing is judged until commands_before_judging commands are recorded.
 *
 * The thread reads the figures on its WAL check timer and logs only when the answer changes, at Warning when the room
 * runs short and at Info when it is enough again.
 */
class WalDiskRoom {
  public:
    /// The answer.
    enum class Room : uint8_t {
        not_judged,   ///< too few commands are recorded yet to say what each costs
        enough,       ///< the free space is at least what the rest of the day needs
        short_of_room ///< the free space is less than what the rest of the day needs
    };

    /// The commands recorded before anything is judged.
    static constexpr int64_t commands_before_judging = 10'000;

    /// What judge() worked out.
    struct Judgement {
        Room room{Room::not_judged};
        int64_t bytes_for_each_command{0}; ///< the WAL's bytes so far divided by the commands recorded
        int64_t bytes_needed{0};           ///< what the commands the venue can still take today would add to the WAL
    };

    /**
     * @brief Judges the room on the WAL's disk.
     * @param[in] free_bytes          The bytes free on the WAL's disk for an ordinary user.
     * @param[in] wal_bytes           The bytes the WAL has written today.
     * @param[in] commands_recorded   The commands the record of command identifiers holds.
     * @param[in] command_capacity    The commands it can hold.
     * @return The answer, with the figures it came from.
     */
    [[nodiscard]] static Judgement judge(int64_t free_bytes, int64_t wal_bytes, int64_t commands_recorded, int64_t command_capacity) {
        Judgement judgement{};
        if (commands_recorded < commands_before_judging) {
            return judgement;
        }
        judgement.bytes_for_each_command = wal_bytes / commands_recorded;
        const int64_t commands_left = command_capacity > commands_recorded ? command_capacity - commands_recorded : 0;
        judgement.bytes_needed = commands_left * judgement.bytes_for_each_command;
        judgement.room = free_bytes >= judgement.bytes_needed ? Room::enough : Room::short_of_room;
        return judgement;
    }

    /**
     * @brief Judges the room on the WAL's disk at start-up, against the busiest day the venue is configured for.
     *
     * No command has been recorded yet when a sequencer starts, so the bytes for each command cannot be measured as
     * judge() measures them; the measured figure from the configuration is used instead. A sequencer started part way
     * through the day finds its WAL already holding some of the day, which counts toward it.
     *
     * @param[in] free_bytes              The bytes free on the WAL's disk for an ordinary user.
     * @param[in] wal_bytes               The bytes the WAL holds already.
     * @param[in] command_capacity        The commands the record of command identifiers is reserved for.
     * @param[in] bytes_for_each_command  What one command adds to the WAL, from the configuration.
     * @return enough or short_of_room, with the figures it came from.
     */
    [[nodiscard]] static Judgement judge_at_start_up(int64_t free_bytes, int64_t wal_bytes, int64_t command_capacity, int64_t bytes_for_each_command) {
        Judgement judgement{};
        judgement.bytes_for_each_command = bytes_for_each_command;
        const int64_t whole_day = command_capacity * bytes_for_each_command;
        judgement.bytes_needed = whole_day > wal_bytes ? whole_day - wal_bytes : 0;
        judgement.room = free_bytes >= judgement.bytes_needed ? Room::enough : Room::short_of_room;
        return judgement;
    }

    /// Notes @p room as the latest answer, and returns whether it differs from the one before. The first answer that is
    /// not not_judged counts as a change only if it is short_of_room: a disk with room enough is not worth a log line.
    [[nodiscard]] bool changed_to(Room room) {
        if (room == Room::not_judged) {
            return false;
        }
        const bool changed = latest_ == Room::not_judged ? room == Room::short_of_room : room != latest_;
        latest_ = room;
        return changed;
    }

  private:
    Room latest_{Room::not_judged};
};

} // namespaces
