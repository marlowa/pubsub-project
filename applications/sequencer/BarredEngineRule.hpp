#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <pubsub_itc_fw/ConnectionID.hpp>

namespace sequencer {

/**
 * @brief Decides when the leading sequencer withdraws its statement that a matching engine may not lead.
 *
 * The sequencer says an engine may not lead once it has judged it to have stopped working while it led
 * (docs/availability/a_matching_engine_that_stops_working.md, section 4.2). Whatever made it stop is in the process that
 * was barred. Watching that process follow shows only that it applies commands, and nothing of a fault that appears only
 * while leading, such as holding back its reports. An engine that has led and is then barred therefore stops with a
 * failure status, and the statement is withdrawn only for another process, and only once the other engine leads, so
 * that the engine that works takes over first (section 5).
 *
 * The sequencer learns when an engine's process started from its answers to EnginePositionQuery. When the process it
 * barred never answered, it cannot compare the times, and a connection other than the one the engine was barred on is
 * what shows the process is new.
 */
class BarredEngineRule {
  public:
    /// What the sequencer knew, when it made the statement, of the process it barred.
    struct Barred {
        /// When that process started, in nanoseconds since the Unix epoch; 0 if it never said.
        int64_t process_started_ns{0};
        /// The connection the engine was on.
        pubsub_itc_fw::ConnectionID connection{};
    };

    /// One answer from the barred engine, and what the sequencer knows as it arrives.
    struct Now {
        /// Whether the engine says it leads.
        bool answer_says_it_leads{false};
        /// When the process that answered started, in nanoseconds since the Unix epoch; 0 if it did not say.
        int64_t answer_process_started_ns{0};
        /// The connection the engine is on now.
        pubsub_itc_fw::ConnectionID connection{};
        /// The engine instance whose RoleAnnouncement says it leads; 0 if none does.
        int64_t leading_engine_instance{0};
    };

    /**
     * @brief Whether the statement that @p instance may not lead is withdrawn, given what was known of the process barred,
     *        @p barred, and what is known now, @p now.
     *
     * @param[in] instance The barred engine instance, 1 or 2.
     * @param[in] barred What was known of the process barred.
     * @param[in] now The engine's answer and the sequencer's knowledge as it arrives.
     * @return true when another process answers for the engine, following, and the other engine leads.
     */
    [[nodiscard]] static bool may_lead_again(int64_t instance, const Barred& barred, const Now& now) {
        if (now.answer_says_it_leads || now.answer_process_started_ns == 0 || now.answer_process_started_ns == barred.process_started_ns) {
            return false;
        }
        if (barred.process_started_ns == 0 && now.connection == barred.connection) {
            return false;
        }
        const int64_t other = instance == 1 ? 2 : 1;
        return now.leading_engine_instance == other;
    }
};

} // namespaces
