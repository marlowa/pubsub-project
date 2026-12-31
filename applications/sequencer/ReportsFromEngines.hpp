#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include <pubsub_itc_fw/ConnectionID.hpp>

#include "EngineReportPosition.hpp"

namespace sequencer {

/**
 * @brief Which of the matching engines' reports this sequencer has received last, and on which connection each engine sends
 *        them now, so that an engine whose connection closed sends again exactly the reports that never arrived.
 *
 * An engine that makes a new connection for reports first asks which report arrived last (ReportsReceivedQuery), and sends
 * every one after it. From that question on, whatever still arrives on its earlier connection is passed over: the answer
 * has been given, so the engine sends those reports again on the new connection, and taking both would give a member the
 * same report twice.
 *
 * One thread, the sequencer's, calls every member function.
 */
class ReportsFromEngines {
  public:
    /**
     * @param[in] high_availability Whether high availability is on. With it off, an engine started again numbers its
     *                              reports from 1 under the same epoch, so the position in the WAL is used only when
     *                              nothing has been received.
     */
    explicit ReportsFromEngines(bool high_availability) : high_availability_(high_availability) {}

    /**
     * @brief The engine @p instance now sends its reports on @p connection, and has asked which arrived last.
     * @param[in] instance      The engine's instance.
     * @param[in] connection    The connection it asked on.
     * @param[in] latest_in_wal The latest report the WAL holds, for a sequencer started since; none when it holds none.
     * @return The last report received; epoch 0 and number 0 when none has been.
     */
    EngineReportPosition engine_asks(int64_t instance, const pubsub_itc_fw::ConnectionID& connection,
                                     const std::optional<EngineReportPosition>& latest_in_wal) {
        auto found = std::find_if(connections_.begin(), connections_.end(), [instance](const Connection& known) { return known.instance == instance; });
        if (found == connections_.end()) {
            found = std::find_if(connections_.begin(), connections_.end(), [](const Connection& known) { return known.instance == 0; });
        }
        if (found != connections_.end()) {
            found->instance = instance;
            found->id = connection;
        }
        if (!last_received_.has_value() || (high_availability_ && latest_in_wal.has_value() && latest_in_wal->is_after(*last_received_))) {
            return latest_in_wal.value_or(EngineReportPosition{});
        }
        return *last_received_;
    }

    /// Whether a report arriving on @p connection is to be taken: whether it is the connection an engine asked on last.
    [[nodiscard]] bool taken_from(const pubsub_itc_fw::ConnectionID& connection) const {
        return std::any_of(connections_.begin(), connections_.end(),
                           [&connection](const Connection& known) { return known.instance != 0 && known.id == connection; });
    }

    /// The report at @p position has arrived. One of an earlier leadership than the last changes nothing.
    void received(const std::optional<EngineReportPosition>& position) {
        if (position.has_value() && (!last_received_.has_value() || position->epoch >= last_received_->epoch)) {
            last_received_ = position;
        }
    }

  private:
    struct Connection {
        int64_t instance{0}; ///< 0 for none
        pubsub_itc_fw::ConnectionID id{};
    };
    static constexpr size_t engines_in_a_pair = 2;

    const bool high_availability_;
    std::array<Connection, engines_in_a_pair> connections_{};
    std::optional<EngineReportPosition> last_received_;
};

} // namespaces
