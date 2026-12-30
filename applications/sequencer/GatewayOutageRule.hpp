#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

namespace sequencer {

/**
 * @brief Decides when an operator is told that no gateway of one protocol is up, and when one is back
 *        (docs/availability/gateway_ha.md, "When no instance of a gateway is up, an operator is told").
 *
 * One gateway instance down is a loss of resilience: its members log on to the other. With every configured instance of a protocol down, the
 * members who use that protocol cannot trade at all, and a person has to be told. The leading sequencer decides it, because every gateway
 * instance is connected to it.
 *
 * An outage is reported once it has lasted for the wait, which gives an instance that is restarted at once time to come back. The wait starts
 * again when this sequencer takes the lead, so that the gateways have time to connect to it. A sequencer that does not lead reports
 * nothing. Once the trading day has ended the gateways stop as they should, and nothing more is reported.
 *
 * It decides; it does not log or send. One thread, the sequencer's, calls every member function.
 */
class GatewayOutageRule {
  public:
    using Clock = std::chrono::steady_clock;

    /// Something an operator is to be told.
    struct Report {
        enum class Kind : uint8_t { OutageBegan, OutageEnded };
        Kind kind{Kind::OutageBegan};
        /// The protocol, from gateway_ids.
        int16_t protocol{0};
        /// How many instances of the protocol's gateway are configured.
        int64_t instances{0};
        /// How long no instance has been up, or was.
        Clock::duration lasted{};
        /// How many members' sessions ended when the last instances were lost.
        int64_t sessions{0};
    };

    /**
     * @param[in] gateways The protocol and instance of each configured gateway.
     * @param[in] wait     How long no instance of a protocol may be up before it is reported.
     */
    GatewayOutageRule(const std::vector<std::pair<int16_t, int16_t>>& gateways, Clock::duration wait) : wait_(wait) {
        for (const auto& [protocol, instance] : gateways) {
            protocols_[protocol].instances.emplace(instance, Instance{});
        }
    }

    /// The gateway instance is connected to this sequencer.
    void connected(int16_t protocol, int16_t instance, Clock::time_point now) {
        const auto found = protocols_.find(protocol);
        if (found == protocols_.end()) {
            return;
        }
        Protocol& state = found->second;
        if (state.down_since.has_value() && state.reported) {
            state.ended = Report{Report::Kind::OutageEnded, protocol, count(state), now - *state.down_since, state.sessions};
        }
        state.down_since.reset();
        state.reported = false;
        state.instances[instance].up = true;
    }

    /// The gateway instance's connection was lost, and with it @p sessions members' sessions ended.
    void lost(int16_t protocol, int16_t instance, int64_t sessions, Clock::time_point now) {
        const auto found = protocols_.find(protocol);
        if (found == protocols_.end()) {
            return;
        }
        Protocol& state = found->second;
        state.instances[instance] = Instance{false, now, sessions};
        begin_if_none_is_up(state, now);
    }

    /// This sequencer leads from now on.
    void started_leading(Clock::time_point now) {
        leading_ = true;
        for (auto& entry : protocols_) {
            Protocol& state = entry.second;
            state.down_since.reset();
            state.reported = false;
            begin_if_none_is_up(state, now);
        }
    }

    /// This sequencer no longer leads: the one that does reports from now on.
    void stopped_leading() {
        leading_ = false;
        for (auto& entry : protocols_) {
            entry.second.reported = false;
            entry.second.ended.reset();
        }
    }

    /// The trading day has ended, so the gateways stop.
    void note_the_day_has_ended() {
        day_has_ended_ = true;
    }

    /// What an operator is to be told now. Each report is returned once. Called about once a second.
    [[nodiscard]] std::vector<Report> check(Clock::time_point now) {
        std::vector<Report> reports;
        if (!leading_ || day_has_ended_) {
            return reports;
        }
        for (auto& [protocol, state] : protocols_) {
            if (state.ended.has_value()) {
                reports.push_back(*state.ended);
                state.ended.reset();
            }
            if (state.down_since.has_value() && !state.reported && now - *state.down_since >= wait_) {
                state.reported = true;
                reports.push_back(Report{Report::Kind::OutageBegan, protocol, count(state), now - *state.down_since, state.sessions});
            }
        }
        return reports;
    }

    /// How many protocols have been reported as having no instance up, and still have none.
    [[nodiscard]] int64_t outages() const {
        return std::count_if(protocols_.begin(), protocols_.end(), [](const auto& entry) { return entry.second.reported; });
    }

  private:
    struct Instance {
        bool up{false};
        // When its connection was last lost, and how many sessions ended then; empty if it has not been connected.
        std::optional<Clock::time_point> lost_at;
        int64_t sessions{0};
    };

    struct Protocol {
        std::map<int16_t, Instance> instances;
        // Since when no instance has been up; empty while one is.
        std::optional<Clock::time_point> down_since;
        bool reported{false};
        int64_t sessions{0};
        // The end of an outage that was reported, until it is reported too.
        std::optional<Report> ended;
    };

    static int64_t count(const Protocol& state) {
        return static_cast<int64_t>(state.instances.size());
    }

    void begin_if_none_is_up(Protocol& state, Clock::time_point now) const {
        const bool one_is_up = std::any_of(state.instances.begin(), state.instances.end(), [](const auto& entry) { return entry.second.up; });
        if (one_is_up || state.down_since.has_value()) {
            return;
        }
        state.down_since = now;
        // Instances lost shortly before the last one belong to the same outage. The sessions of one lost long before have logged on
        // to another instance since, and are counted there.
        state.sessions = 0;
        for (const auto& entry : state.instances) {
            const Instance& instance = entry.second;
            if (instance.lost_at.has_value() && now - *instance.lost_at <= wait_) {
                state.sessions += instance.sessions;
            }
        }
    }

    Clock::duration wait_;
    std::map<int16_t, Protocol> protocols_;
    bool leading_{false};
    bool day_has_ended_{false};
};

} // namespaces
