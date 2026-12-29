#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint> // IWYU pragma: keep
#include <optional>
#include <string>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>

#include "MemberLiveness.hpp"
#include "MemberReportSource.hpp"
#include "ReportsNotYetTaken.hpp"
#include "SessionThrottles.hpp"

#include <venue_messages.hpp>

namespace binary_order_gateway {

/**
 * @brief One logged-on binary client connection.
 *
 * Far smaller than its FIX counterpart, and deliberately so. A FIX session has to
 * track sequence numbers and resends because it runs over a bare byte stream that it
 * must itself keep ordered. Here the framework's PDU transport already frames and
 * orders what is sent on a connection. What it cannot do is notice a member whose
 * machine or network has been lost, which closes nothing, so a session does keep track
 * of heartbeats.
 */
struct BinarySession {
    /** @brief The client's connection, and the key the sequencer routes ERs back by. */
    pubsub_itc_fw::ConnectionID connection_id;

    /** @brief Identity from the Logon PDU; travels on the envelope for audit. */
    std::string comp_id;

    /**
     * @brief Whether Logon has been accepted and authentication has succeeded.
     *
     * A connection exists before its client has identified itself, and identifying itself
     * is not enough -- the SCRAM exchange has to complete first. Orders arriving before
     * then are refused, so nothing reaches the book from an unauthenticated session.
     */
    bool logged_on{false};

    /**
     * @brief This comp id's cancel-on-disconnect settings, from AuthenticationResult.
     *
     * Empty means no stored preference, so the gateway's own [cancel_on_disconnect]
     * configuration applies -- which is not the same as false or zero. See the note on
     * the DSL message.
     */
    std::optional<bool> cancel_on_disconnect_enabled;
    std::optional<int32_t> cancel_on_disconnect_grace_period_seconds;

    /**
     * @brief This session's limits on new orders, amends and cancels per second.
     *
     * Created from the comp id's limits on AuthenticationResult when the logon is granted, and
     * fixed for as long as the session is open. See docs/venue/gateway_throttles.md.
     */
    fix_common::SessionThrottles throttles;

    /**
     * @brief Counters for the identifiers on a rejected ExecutionReport this gateway makes itself.
     *
     * An order the gateway refuses never reaches the matching engine, so the gateway names it,
     * GW-ORD-n and GW-EXEC-n, as the FIX gateway does.
     */
    int64_t order_id_counter{1};
    int64_t exec_id_counter{1};

    /**
     * @brief The WAL sequence number of the last execution report sent to this session's member.
     *
     * It starts as the number the member gave in its Logon, the last report it had received, and the leading sequencer is
     * asked for every report after it. If this gateway has to ask again on the same connection, because the member fell
     * behind or another sequencer now leads, it names the last report it has sent since.
     */
    int64_t last_report_delivered{0};

    /// Whether the member's reports are live or come from the leading sequencer's WAL, and which connection's are passed on.
    fix_common::MemberReportSource report_source;

    /// How many reports the member's connection may not have taken yet.
    fix_common::ReportsNotYetTaken reports_not_yet_taken;

    /// The batches of reports the leading sequencer has sent for this member from its WAL (MemberBatchEnd) that it has yet to
    /// be told the member's connection has taken. It is told when everything waiting for the connection has been written.
    std::vector<pubsub_itc_fw_app::MemberBatchTaken> batches_to_confirm;

    /** @brief True between sending the AuthenticationRequest and the result arriving. */
    bool auth_pending{false};

    /** @brief The venue the client named in its Logon, retained for audit. */
    std::string target_comp_id;

    /** @brief Random nonce this session contributed to the SCRAM exchange. */
    std::vector<uint8_t> scram_client_nonce;

    /** @brief ServerSignature this session expects back, to authenticate the server in turn. */
    std::vector<uint8_t> scram_expected_server_signature;

    /**
     * @brief The password from Logon, held only until the SCRAM proof is derived.
     *
     * Zeroed and released the moment the derivation is done, so a session that is merely
     * open is not also a place a password is sitting in memory.
     */
    std::string client_password;

    /** @brief Passes if the authentication service does not answer, so a logon cannot hang: a deadline in the gateway's
     *         table of session deadlines. */
    pubsub_itc_fw::DeadlineID scram_auth_deadline{};

    /// How many seconds either side may send nothing before it must send a Heartbeat, as the member asked in its Logon.
    int32_t heartbeat_interval_seconds{0};

    /// When to send the member a Heartbeat, and when it has been silent for too long. In use once the member is logged on.
    MemberLiveness liveness;

    /// Passes once a second while the member is logged on: a deadline in the same table.
    pubsub_itc_fw::DeadlineID liveness_deadline{};

    /// How many Heartbeats this member has been sent.
    int64_t heartbeats_sent{0};
};

} // namespaces
