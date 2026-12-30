#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

#include <fmt/format.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Where a component sends its test events, if anywhere.
 *
 * Only a test gives a component this section: a component with none sends no test events and opens no connection
 * for them. See docs/availability/test_events.md.
 */
struct TestEventsConfiguration {
    /// Whether the component sends test events. False when the configuration has no [test_events] section.
    bool enabled{false};

    /// The host of the test's listener, normally 127.0.0.1.
    std::string host;

    /// The port of the test's listener, which the operating system chose when the test opened it.
    uint16_t port{0};

    /// The name the test knows the component by, such as "sequencer_primary", which the component's threads give in
    /// their introduction. The test chooses it, because only the test knows which of its processes this is.
    std::string component;

    /// The comp ids whose orders an application reports the outcome of, one test event per order, from the optional
    /// `report_orders_of` key. Empty when the key is absent: no outcome is reported for any order. Only the orders
    /// whose reports reach no member, or whose checks no member can make, are meant to be listed here, so that the
    /// per-order events stay confined to the scenarios that need them.
    std::vector<std::string> report_orders_of;

    /// The comp ids whose execution reports are expected to reach no member's session, from the optional
    /// `comp_ids_without_session` key; empty when it is absent. Read by the sequencer: a report for one of these is
    /// counted when it is dropped, but logged at Debug, with no test event, because a test sends commands under such a
    /// comp id straight to the sequencer, with no gateway holding a session for it. Only a component started by a test
    /// has a [test_events] section, so a deployed venue cannot be told to stay quiet about a member.
    std::vector<std::string> comp_ids_without_session;

    /// How long a gateway waits, after one of its links to a sequencer comes up, before it announces the sessions it
    /// holds, in milliseconds, from the optional `delay_session_announcements_ms` key; 0, no wait, when it is absent.
    /// Read by the gateways. It lets a test make a sequencer lead before it has been told of the sessions; see
    /// docs/availability/reports_held_until_sessions_are_announced.md.
    int32_t delay_session_announcements_ms{0};

    /// How long the sequencer spends on each report from a matching engine, in microseconds, from the optional
    /// `read_reports_slowly_us` key; 0, no extra time, when it is absent. Read by the sequencer. When set, it also limits
    /// each connection for reports from an engine to 64 messages waiting in its queue, so that the reports it cannot keep
    /// up with stay in the engine's socket and back up into the engine's own queue of waiting sends, as they would behind a
    /// sequencer that truly could not keep up. A test uses it to show what an engine's pacing prevents
    /// (docs/availability/pacing_the_engines_reports.md, BUG-0234).
    int32_t read_reports_slowly_us{0};

    /// How long the arbiter waits before each write of its leaders' statements to disk, in milliseconds, from the optional
    /// `delay_statement_writes_ms` key; 0, no wait, when it is absent. Read by the arbiter. A test uses it to make the disk
    /// as slow as one that stalled, and show that the arbiter goes on answering lease requests meanwhile
    /// (docs/availability/recording_statements_in_the_background.md, BUG-0142).
    int32_t delay_statement_writes_ms{0};

    /// The ClOrdID of a new order or cancel the matching engine dies applying, from the optional `die_applying_cl_ord_id` key;
    /// empty, for none, when it is absent. Read by the matching engine, which aborts where it would apply a command
    /// with this ClOrdID, after recording in its open-order region that it is applying it, unless the command is voided or
    /// applied already. It lets a test give the engines a command that crashes them; see
    /// docs/availability/voided_commands.md, section 4.
    std::string die_applying_cl_ord_id;

    /// Whether the matching engine dies applying that command only once, from the optional `die_applying_once` key; false
    /// when it is absent. When true, an engine whose region records that it died applying the command applies it the next
    /// time, as an engine that died for some reason other than the command would. When false, it dies every time, as an
    /// engine does on a command that reaches a defect in it.
    bool die_applying_once{false};

    /// The ClOrdID of a new order after which the matching engine acts as if its lease ran out and it was at once granted
    /// another, from the optional `lose_and_regain_lease_after_cl_ord_id` key; empty, for none, when it is absent. Read
    /// by the matching engine, which, leading, does so once, just after it applies a new order with this ClOrdID: it
    /// stops leading, asks to be caught up to follow, and then asks to be caught up to lead, as it does when the arbiter
    /// is lost and its peer grants it a lease at once. It lets a test make that happen every time rather than by chance
    /// (BUG-0218).
    std::string lose_and_regain_lease_after_cl_ord_id;

    /// The ClOrdID of a new order after which the matching engine stops applying commands, from the optional
    /// `stop_applying_after_cl_ord_id` key; empty, for none, when it is absent. Read by the matching engine, which, once
    /// it has applied a new order with this ClOrdID while it leads, passes over every later command from the sequencers
    /// without applying it, while it stays connected, answers the sequencer's questions about its position and renews its
    /// lease. It lets a test give the venue an engine that stays connected and has stopped working, which the leading
    /// sequencer must notice (docs/availability/a_matching_engine_that_stops_working.md, section 8).
    std::string stop_applying_after_cl_ord_id;

    /// The ClOrdID of a new order after which the matching engine sends no more reports, from the optional
    /// `stop_sending_reports_after_cl_ord_id` key; empty, for none, when it is absent. Read by the matching engine, which,
    /// once it has applied a new order with this ClOrdID while it leads, goes on applying every command it is sent and holds
    /// every report it produces, while it stays connected, answers the sequencer's questions about its position and renews
    /// its lease. It lets a test give the venue an engine that applies commands and has stopped sending their reports, which
    /// the leading sequencer must notice (docs/availability/a_matching_engine_that_stops_working.md, section 8).
    std::string stop_sending_reports_after_cl_ord_id;

    /// The ClOrdID of a new order that is lost once on its way to a matching engine catching up, from the optional
    /// `withhold_from_catch_up_cl_ord_id` key; empty, for none, when it is absent. Read by the sequencer. The first time its
    /// reading thread sends a new order with this ClOrdID, it counts the record as sent, but sends it so that the engine
    /// drops it. It lets a test show that an engine a record did not reach does not act (R-0101).
    std::string withhold_from_catch_up_cl_ord_id;

    /// Whether the matching engine holds back each sequencer's order connection until it knows whether it leads or
    /// follows, from the optional `hold_sequencer_connections_until_role_decided` key; false when it is absent. Read by
    /// the matching engine, with high availability on. While the engine is starting, it stops reading from each order
    /// connection a sequencer makes to it, and does not treat the connection as made. Once the engine agrees that its
    /// peer leads, or is told that it leads itself, it reads from each connection again and treats it as made at that
    /// moment. A restarted engine then always agrees that its peer leads before it deals with any sequencer, which
    /// otherwise happens only when a lease request from its peer happens to arrive before the sequencers connect. It
    /// lets a test take that way every time (docs/bug_list.md BUG-0225 and BUG-0233).
    bool hold_sequencer_connections_until_role_decided{false};

    /// Whether the sequencer's lease tick is an ordinary timer, whose event waits its turn in the thread's queue behind
    /// every message ahead of it, rather than one checked by the clock before each message; from the optional
    /// `lease_tick_not_checked_between_messages` key, false when it is absent. Read by the sequencer. A leader whose
    /// lease runs out while messages wait then acts on them before it notices, which a test uses to show that its check
    /// fails without the check between messages (docs/bug_list.md, BUG-0262).
    bool lease_tick_not_checked_between_messages{false};

    /// Whether the matching engine pauses the commands arriving when too many of its reports wait on the leading
    /// sequencer's connection, from the optional `pace_reports` key; true when it is absent. Read by the matching engine.
    /// Set false, the engine still counts the reports waiting and says at the end of a catch-up how many there were at
    /// most, but never pauses, so that a test can show what pacing prevents (docs/availability/pacing_the_engines_reports.md,
    /// BUG-0234).
    bool pace_reports{true};

    /// Whether reports for @p comp_id are expected to reach no member's session.
    [[nodiscard]] bool expects_no_session_for(std::string_view comp_id) const {
        return std::any_of(comp_ids_without_session.begin(), comp_ids_without_session.end(), [&](const auto& listed) { return listed == comp_id; });
    }

    /// Whether the outcome of orders from @p comp_id is to be reported.
    [[nodiscard]] bool reports_orders_of(std::string_view comp_id) const {
        return std::any_of(report_orders_of.begin(), report_orders_of.end(), [&](const auto& listed) { return listed == comp_id; });
    }
};

/**
 * @brief Reads the optional `[test_events]` section, shared by every component that sends test events.
 *
 * Expected shape, written by the test into the configuration it starts the component with:
 *
 *     [test_events]
 *     host = "127.0.0.1"
 *     port = 45123
 *     component = "sequencer_primary"
 *     report_orders_of = ["INJECT-TEST"]
 *
 * The section is optional as a whole, and absent means no test events. Once present, host, port and component are
 * required: a half-filled section is a mistake in the test, and guessing the missing part would hide it.
 * `report_orders_of` is optional, and only an application that reports the outcome of orders reads it. So are
 * `comp_ids_without_session` and `read_reports_slowly_us`, read by the sequencer, `delay_statement_writes_ms`, read by the arbiter,
 * `delay_session_announcements_ms`, read by the gateways, and `die_applying_cl_ord_id`, `die_applying_once`, `lose_and_regain_lease_after_cl_ord_id`,
 * `hold_sequencer_connections_until_role_decided` and `pace_reports`, read by the matching engine, and
 * `lease_tick_not_checked_between_messages`, read by the sequencer.
 */
class TestEventsConfigurationLoader {
  public:
    static TestEventsConfiguration load(const TomlConfiguration& toml) {
        TestEventsConfiguration configuration;
        std::string host;
        const auto [has_host, host_error] = toml.get_required("test_events.host", host);
        if (!has_host) {
            return configuration;
        }
        configuration.enabled = true;
        configuration.host = host;
        int32_t port = 0;
        toml.get_required_except("test_events.port", port);
        if (host.empty()) {
            throw ConfigurationException("test_events.host must not be empty");
        }
        if (port <= 0 || port > UINT16_MAX) {
            throw ConfigurationException(fmt::format("test_events.port must be in range [1, 65535], got {}", port));
        }
        configuration.port = static_cast<uint16_t>(port);
        toml.get_required_except("test_events.component", configuration.component);
        if (configuration.component.empty()) {
            throw ConfigurationException("test_events.component must not be empty");
        }
        if (toml.has_key("test_events.report_orders_of")) {
            toml.get_required_except("test_events.report_orders_of", configuration.report_orders_of);
        }
        if (toml.has_key("test_events.comp_ids_without_session")) {
            toml.get_required_except("test_events.comp_ids_without_session", configuration.comp_ids_without_session);
        }
        if (toml.has_key("test_events.delay_statement_writes_ms")) {
            toml.get_required_except("test_events.delay_statement_writes_ms", configuration.delay_statement_writes_ms);
            if (configuration.delay_statement_writes_ms < 0) {
                throw ConfigurationException(
                    fmt::format("test_events.delay_statement_writes_ms must not be negative, got {}", configuration.delay_statement_writes_ms));
            }
        }
        if (toml.has_key("test_events.read_reports_slowly_us")) {
            toml.get_required_except("test_events.read_reports_slowly_us", configuration.read_reports_slowly_us);
            if (configuration.read_reports_slowly_us < 0) {
                throw ConfigurationException(
                    fmt::format("test_events.read_reports_slowly_us must not be negative, got {}", configuration.read_reports_slowly_us));
            }
        }
        if (toml.has_key("test_events.delay_session_announcements_ms")) {
            toml.get_required_except("test_events.delay_session_announcements_ms", configuration.delay_session_announcements_ms);
            if (configuration.delay_session_announcements_ms < 0) {
                throw ConfigurationException(
                    fmt::format("test_events.delay_session_announcements_ms must not be negative, got {}", configuration.delay_session_announcements_ms));
            }
        }
        if (toml.has_key("test_events.die_applying_cl_ord_id")) {
            toml.get_required_except("test_events.die_applying_cl_ord_id", configuration.die_applying_cl_ord_id);
        }
        if (toml.has_key("test_events.die_applying_once")) {
            toml.get_required_except("test_events.die_applying_once", configuration.die_applying_once);
        }
        if (toml.has_key("test_events.lose_and_regain_lease_after_cl_ord_id")) {
            toml.get_required_except("test_events.lose_and_regain_lease_after_cl_ord_id", configuration.lose_and_regain_lease_after_cl_ord_id);
        }
        if (toml.has_key("test_events.stop_applying_after_cl_ord_id")) {
            toml.get_required_except("test_events.stop_applying_after_cl_ord_id", configuration.stop_applying_after_cl_ord_id);
        }
        if (toml.has_key("test_events.stop_sending_reports_after_cl_ord_id")) {
            toml.get_required_except("test_events.stop_sending_reports_after_cl_ord_id", configuration.stop_sending_reports_after_cl_ord_id);
        }
        if (toml.has_key("test_events.withhold_from_catch_up_cl_ord_id")) {
            toml.get_required_except("test_events.withhold_from_catch_up_cl_ord_id", configuration.withhold_from_catch_up_cl_ord_id);
        }
        if (toml.has_key("test_events.hold_sequencer_connections_until_role_decided")) {
            toml.get_required_except("test_events.hold_sequencer_connections_until_role_decided", configuration.hold_sequencer_connections_until_role_decided);
        }
        if (toml.has_key("test_events.lease_tick_not_checked_between_messages")) {
            toml.get_required_except("test_events.lease_tick_not_checked_between_messages", configuration.lease_tick_not_checked_between_messages);
        }
        if (toml.has_key("test_events.pace_reports")) {
            toml.get_required_except("test_events.pace_reports", configuration.pace_reports);
        }
        return configuration;
    }
};

} // namespaces
