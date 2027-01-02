#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <cstdint> // IWYU pragma: keep
#include <optional>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include <matching_engine_test_events.hpp>
#include <venue_messages.hpp>

#include "HeldEngineReport.hpp"
#include "NumberedReports.hpp"
#include "SessionIdentity.hpp"

namespace matching_engine {

/// Which sequencer a connection for reports goes to.
enum class ReportsSequencer : uint8_t { primary, secondary };

/**
 * @brief What the matching engine thread supplies so that EngineReportSending can send reports and tell the test.
 */
class EngineReportSendingLinksInterface {
  public:
    virtual ~EngineReportSendingLinksInterface() = default;

    /**
     * @brief Sends @p envelope, a report from the engine, on @p connection, a connection for reports to a sequencer.
     *
     * A member is waiting for the report, so it is sent at once rather than gathered with others.
     *
     * @param[in] connection The connection to send it on.
     * @param[in] seq_no     The number of the command the report answers, sent in the transport header.
     * @param[in] envelope   The report in its WalRecord envelope, numbered. Valid only during the call.
     */
    virtual void send_report(const pubsub_itc_fw::ConnectionID& connection, int64_t seq_no, const pubsub_itc_fw_app::WalRecord& envelope) = 0;

    /**
     * @brief Reports that @p sequencer has not received can no longer be sent to it, because later ones have taken their
     *        place in the store.
     * @param[in] sequencer The sequencer.
     * @param[in] received  The last report it has received.
     * @param[in] lost      The last report that can no longer be sent.
     */
    virtual void reports_lost(ReportsSequencer sequencer, const NumberedReports::Position& received, const NumberedReports::Position& lost) = 0;

    /// The test event ReportsHeld: reports have begun to be held because there is no connection for reports, with
    /// @p count held, counting the one that began it.
    virtual void reports_held(int64_t count) = 0;

    /// The test event ReportsReleased: @p count held reports are being sent, for @p reason.
    virtual void reports_released(pubsub_itc_fw_app::ReleaseReason reason, int64_t count) = 0;

    /// The test event ReportsDiscarded: @p count held reports were discarded.
    virtual void reports_discarded(int64_t count) = 0;
};

/**
 * @brief Sends each report the matching engine produces to both sequencers, numbered, or keeps it until it can be sent
 *        (docs/venue/dividing_the_sequencer_and_matching_engine.md, section 6.2).
 *
 * The leading sequencer forwards each report to the member; the other keeps it, in case it takes the lead
 * (docs/availability/change_of_sequencer_leader.md, section 4.4). Each report carries its position in the reports this
 * engine has produced while leading under its epoch, counted from 1 under each epoch.
 *
 * **Every numbered report is kept** in a store of the most recent ones (NumberedReports), whether or not it could be sent.
 * So a report on its way to a sequencer when the connection closes is not lost:
 *
 * 1. Nothing is sent on a new connection until the sequencer has said which report it received last (received_through).
 *    The engine's thread asks as soon as the connection is made.
 * 2. Every later report is then sent, in order, with the number it had. None is marked as a possible repeat for that, because
 *    the sequencer has not received it.
 * 3. Only after those is a report sent as it is produced. If one were sent first, the sequencer's WAL would hold a later
 *    report and not the ones before it, and would seem to hold them all.
 *
 * Many reports are not sent all at once, which would fill the connection: at most reports_at_once are, or fewer
 * when they are large, and the rest as the connection writes them (connection_written).
 *
 * **A report is held, and not yet numbered, until the engine knows whether it serves.** An engine catching up for a purpose
 * other than leading may yet learn that its peer leads, and then it serves nobody. Its reports are held, up to
 * max_held_reports, and sent if it takes the lead (release_now_serving) or discarded if it follows (discard). Past the
 * limit, reports are sent as they are produced, and that is said once at Warning: a member that already holds a report can
 * discard a repeat, and one that never receives it cannot recover.
 *
 * One thread, the engine's, calls every member function.
 */
class EngineReportSending {
  public:
    using Sequencer = ReportsSequencer;

    /// The most reports held at once because the engine does not know whether it serves.
    static constexpr size_t max_held_reports = 50'000;

    /// The size of the store of held reports, allocated when this is made and never grown: room for every report the engine
    /// kept while it followed, which are all handed to hold() when it takes the lead (FollowerReportComparison's
    /// max_kept_reports), and for max_held_reports of its own (docs/bug_list.md, BUG-0273). The bytes they may take are given
    /// when this is made.
    static constexpr size_t held_report_capacity = 100'000;

    /// How many numbered reports are kept: the same, and in as many bytes, so that every report handed over when the
    /// engine takes the lead can be sent again too.
    static constexpr int64_t numbered_report_capacity = 100'000;

    /// The most kept reports sent on a connection before waiting for it to write them. Fewer are sent when they reach the
    /// number of bytes given when this is made. Both limits are the ones at which the pacing of reports asks to be told when
    /// the connection has written them (EngineReportPacing), so the rest always follow.
    static constexpr int64_t reports_at_once = 4096;

    /**
     * @param[in] high_availability Whether high availability is on. With it off, an engine started again numbers its
     *                              reports from 1 under the same epoch, so what a sequencer says it has received when the
     *                              engine first connects to it is of the process before, and is passed over.
     * @param[in] links              How reports are sent and the test told.
     * @param[in] logger             Where what happens is logged.
     * @param[in] kept_bytes         The most bytes that the reports held may take, and likewise the numbered reports.
     * @param[in] bytes_at_once      Once this many bytes of kept reports have been sent on a connection, the rest wait until
     *                               it has written them. The same number as EngineReportPacing is given.
     */
    EngineReportSending(bool high_availability, EngineReportSendingLinksInterface& links, pubsub_itc_fw::QuillLogger& logger, int64_t kept_bytes,
                        int64_t bytes_at_once);

    /// The connection for reports to @p sequencer is established, as @p connection. Nothing is sent on it until
    /// received_through is called for it.
    void connection_established(Sequencer sequencer, const pubsub_itc_fw::ConnectionID& connection);

    /// The connection for reports to @p sequencer is lost.
    void connection_lost(Sequencer sequencer);

    /// The connection for reports to @p sequencer, or an invalid one when it is not up.
    [[nodiscard]] const pubsub_itc_fw::ConnectionID& connection(Sequencer sequencer) const {
        return destination_of(sequencer).connection;
    }

    /// @p sequencer has said that the last report it received is at @p position, number 0 for none. Every later report kept
    /// is sent to it, and from now on each report as it is produced.
    void received_through(Sequencer sequencer, const NumberedReports::Position& position);

    /// Everything asked to be written on @p connection has been: more of the kept reports are sent on it, if any wait.
    void connection_written(const pubsub_itc_fw::ConnectionID& connection);

    /// A report the engine has just produced.
    struct Report {
        const uint8_t* bytes{nullptr}; ///< the encoded ExecutionReport; valid only during the call
        size_t size{0};
        int64_t seq_no{0};             ///< the number of the command it answers, or 0 for none
        int64_t produced_by_seq_no{0}; ///< the number of the command being applied when it was produced
        const fix_common::SessionIdentity* session{nullptr};
        bool poss_resend{false};
        /// The time the member's gateway read the order, for the gateway's measure of its round trip.
        bool has_gateway_ingress_ns{false};
        int64_t gateway_ingress_ns{0};
    };

    /**
     * @brief Sends @p report, numbered under @p epoch, or keeps it until it can be sent.
     * @param[in] report                 The report.
     * @param[in] epoch                  The engine's epoch now.
     * @param[in] holding_until_entitled Whether the engine is catching up for a purpose other than leading, and so does
     *                                   not yet know whether it serves.
     * @return Whether it was sent now, to either sequencer.
     */
    bool send(const Report& report, int32_t epoch, bool holding_until_entitled);

    /// The engine now serves: every held report is numbered under @p epoch, and sent.
    void release_now_serving(int32_t epoch);

    /// The engine follows and serves nobody: every held report is discarded, and the number said, with @p reason. The
    /// numbered ones are forgotten too: whatever the WAL lacks of them, the engine that leads now sends.
    void discard(const char* reason);

    /// Holds @p report, kept while the engine followed and now owed to its member because the engine takes the lead.
    void hold(const HeldEngineReport& report);

    /// Numbers under @p epoch every report handed to hold(), and sends them, saying nothing.
    void send_held(int32_t epoch);

    /// How many reports have not been sent to any sequencer.
    [[nodiscard]] size_t held() const {
        return held_.size() + static_cast<size_t>(numbered_.end() - std::max(sent_to_either_before_, numbered_.begin()));
    }

    /// How many reports wait to be sent to @p sequencer, which has said what it received: the leading sequencer judges whether
    /// this engine sends its reports by this count (docs/availability/a_matching_engine_that_stops_working.md, section 3).
    /// None while its connection is down or it has not yet answered, because they then wait for the sequencer and not for
    /// this engine. One held because the engine does not know whether it serves counts.
    [[nodiscard]] size_t held_not_sent_to(Sequencer sequencer) const {
        const Destination& destination = destination_of(sequencer);
        if (!destination.answered) {
            return 0;
        }
        return held_.size() + static_cast<size_t>(numbered_.end() - std::max(destination.next, numbered_.begin()));
    }

    /// The epoch under which the last report was numbered; 0 when none has been.
    [[nodiscard]] int32_t last_numbered_epoch() const {
        return report_number_epoch_;
    }

    /// The number of the last report numbered, under last_numbered_epoch(); 0 when none has been.
    [[nodiscard]] int64_t last_numbered() const {
        return report_number_;
    }

  private:
    // What is known of one of the two sequencers.
    struct Destination {
        Sequencer sequencer;
        pubsub_itc_fw::ConnectionID connection{};
        // Whether the sequencer has said on this connection what it received last; until then nothing is sent on it.
        bool answered{false};
        // Whether it has ever said so to this process.
        bool answered_before{false};
        // The place in numbered_ of the next report to send it.
        int64_t next{0};
    };

    [[nodiscard]] const Destination& destination_of(Sequencer sequencer) const {
        return sequencer == Sequencer::primary ? primary_ : secondary_;
    }
    [[nodiscard]] Destination& destination_of(Sequencer sequencer) {
        return sequencer == Sequencer::primary ? primary_ : secondary_;
    }

    // Gives @p report the next number under @p epoch and puts it with the numbered reports; returns its place.
    int64_t number(HeldEngineReport& report, int32_t epoch);
    // Sends @p destination the numbered reports it is to have next, up to reports_at_once of them, or bytes_at_once_ bytes.
    void send_next(Destination& destination);
    void send_next_to_both();
    // Sends one numbered report to @p destination, with the time its member's gateway read the command, if it is to be measured.
    void send_to(Destination& destination, const HeldEngineReport& report, const std::optional<int64_t>& gateway_ingress_ns);
    // A report as produced, as a HeldEngineReport pointing at its bytes, for a store to copy.
    static HeldEngineReport held_report_of(const Report& report);
    // Copies @p report's bytes into held_bytes_ and appends it to held_, unless the store has no room for it; returns
    // whether it was held.
    bool store(const HeldEngineReport& report);
    void forget_held();

    const bool high_availability_;
    EngineReportSendingLinksInterface& links_;
    pubsub_itc_fw::QuillLogger& logger_;
    const int64_t bytes_at_once_;

    Destination primary_{Sequencer::primary};
    Destination secondary_{Sequencer::secondary};

    // The numbered reports, and the place before which each has been sent to at least one sequencer.
    NumberedReports numbered_;
    int64_t sent_to_either_before_{0};

    // The held reports, oldest first, each pointing at its bytes in held_bytes_. held_ is reserved to held_report_capacity
    // and held_bytes_ allocated whole when this is made, so that holding a report allocates nothing.
    std::vector<HeldEngineReport> held_;
    std::vector<uint8_t> held_bytes_;
    // How much of held_bytes_ the held reports use, from its start.
    size_t held_bytes_used_{0};
    // Whether a report handed to hold() did not fit, so that it is said once, until the held reports are next all sent
    // or discarded.
    bool handed_over_report_lost_{false};
    // Whether the limit was reached while holding until the engine knows whether it serves: said once, until the held
    // reports are next all sent or discarded.
    bool overflowed_until_entitled_{false};
    // Whether reports are being kept for want of a connection, so that the start of it is said once.
    bool waiting_for_connection_{false};

    // How many reports this engine has numbered under report_number_epoch_.
    int64_t report_number_{0};
    int32_t report_number_epoch_{0};
};

} // namespaces
