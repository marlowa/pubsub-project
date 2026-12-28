#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace fix_common {

/**
 * @brief Where an order gateway takes one member's execution reports from, so that the member is sent each once and in
 *        order (docs/availability/pacing_each_members_reports.md, section 6).
 *
 * A member's reports are either live, sent by the leading sequencer as they are produced, or read by it from its WAL,
 * because the member is behind. Both arrive as the same message. A member that logs on starts behind: its gateway asks for
 * its reports (UndeliveredReportsRequest), and passes on none until the leader says that it has started to send them
 * (MemberReportsStart). From then on it passes on only those from that leader's connection, until the leader says that
 * the member has caught up (MemberReportsComplete), when the member's reports are live.
 *
 * A member whose reports are live falls behind when too many wait for its connection (ReportsNotYetTaken). Its gateway then passes on
 * nothing more, waits until the connection has taken what was waiting, and asks for the rest from the WAL, as at a logon.
 *
 * The gateway asks again when a new sequencer leads, or a connection to one is made again, before the member has caught up. Each request has a
 * number, which the leader's answers repeat, so that what is still arriving for an earlier request is not passed on.
 */
class MemberReportSource {
  public:
    /// The gateway is asking for the member's reports, in request @p request_id. None is passed on until it is answered.
    void asked(int64_t request_id) {
        stage_ = Stage::Asked;
        request_id_ = request_id;
        connection_ = 0;
    }

    /// The sequencer on @p connection has started to answer @p request_id. @return Whether that is the latest request.
    [[nodiscard]] bool started(int64_t request_id, int connection) {
        if (stage_ != Stage::Asked || request_id != request_id_) {
            return false;
        }
        stage_ = Stage::FromTheWal;
        connection_ = connection;
        return true;
    }

    /// The sequencer on @p connection says that the member has caught up. @return Whether its reports are live from now on.
    [[nodiscard]] bool completed(int64_t request_id, int connection) {
        if (stage_ != Stage::FromTheWal || request_id != request_id_ || connection != connection_) {
            return false;
        }
        stage_ = Stage::Live;
        return true;
    }

    /// Too much is waiting for the member's connection. Nothing more is passed on until the gateway asks, which it does once
    /// the connection has taken what is waiting.
    void fell_behind() {
        stage_ = Stage::FellBehind;
    }

    /// Whether the member has fallen behind, and its gateway has yet to ask for its reports.
    [[nodiscard]] bool has_fallen_behind() const {
        return stage_ == Stage::FellBehind;
    }

    /// Whether a report that arrived on @p connection is passed on to the member. One that is not is in the WAL, and the
    /// leader sends it from there.
    [[nodiscard]] bool passes_on(int connection) const {
        return stage_ == Stage::Live || (stage_ == Stage::FromTheWal && connection == connection_);
    }

    /// Whether the member's reports have been asked for, and it has not yet caught up.
    [[nodiscard]] bool behind() const {
        return stage_ == Stage::Asked || stage_ == Stage::FromTheWal;
    }

  private:
    enum class Stage : int8_t {
        NotAsked,   ///< The member's logon is not settled.
        Asked,      ///< The leader has yet to say that it has started.
        FromTheWal, ///< The leader on connection_ is sending the member's reports from its WAL.
        Live,
        FellBehind ///< The gateway asks once the member's connection has taken what is waiting for it.
    };
    Stage stage_{Stage::NotAsked};
    int64_t request_id_{0};
    int connection_{0};
};

} // namespaces
