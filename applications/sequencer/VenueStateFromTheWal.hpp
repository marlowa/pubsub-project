#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint> // IWYU pragma: keep
#include <optional>
#include <string_view>
#include <vector>

#include <pubsub_itc_fw/QuillLogger.hpp>

#include "EngineReportPosition.hpp"
#include "FirmShares.hpp"
#include "SessionCancelsPending.hpp"
#include "TradingHaltState.hpp"
#include "TradingPhaseState.hpp"
#include "TradingScheduleState.hpp"
#include "VoidedCommandList.hpp"

namespace sequencer {

/**
 * @brief The facts the sequencer reads from its WAL, which every instance keeps whether it leads or follows: the trading
 *        day and the phase, the day's schedule, whether trading is halted, which commands are voided, and the highest
 *        command a report answers (docs/venue/dividing_the_sequencer_and_matching_engine.md, section 6.10).
 *
 * Every record is noted in one way, note_record(), told how the instance came to hold it:
 *
 * | Fact                                   | read_at_open | written_as_follower | written_by_this_leader |
 * |----------------------------------------|--------------|---------------------|------------------------|
 * | the trading day and the phase          | yes          | yes                 | yes                    |
 * | the day's schedule                     | yes          | yes                 | yes                    |
 * | whether trading is halted              | yes          | yes                 | yes                    |
 * | the voided commands                    | yes          | yes                 | yes, and the engines are sent the voids once its record is committed |
 * | the highest command a report answers   | yes          | yes                 | yes                    |
 *
 * The trading day and the phase come from the TechnicalEvent records: the first record of the day's WAL is the one that
 * enters the start of day, and it fixes the trading day (TradingPhaseState). The schedule comes from the TradingSchedule
 * records: the latest one is the schedule (TradingScheduleState). Nothing here reads a clock. A record that
 * does not decode is said at Error when the WAL is opened, because a void in it would not be kept.
 *
 * When records are discarded from the WAL, the voids and halts after the point are discarded too. The highest command
 * answered is not lowered: a figure too high only declines a void that could have been written, which costs the rest of
 * the day but never voids a command an engine went past.
 *
 * One thread, the sequencer's, calls every member function.
 */
class VenueStateFromTheWal {
  public:
    /// How the instance came to hold a record.
    enum class How : uint8_t { read_at_open, written_as_follower, written_by_this_leader };

    /// What a record says that this part reads: its command or report, and two fields of its envelope.
    struct Record {
        int16_t pdu_id{0};               ///< the message type of the command or report the envelope carries
        const uint8_t* payload{nullptr}; ///< that command or report, encoded
        size_t size{0};
        bool has_answers_seq_no{false}; ///< for a report: the command it answers
        int64_t answers_seq_no{0};
        int64_t produced_by_seq_no{0}; ///< for a report: the command whose application produced it; zero on every other record
        bool has_trading_date{false};  ///< for a command: the trading date its leader wrote on it
        int32_t trading_date{0};
        int64_t wall_time_ns{0};         ///< when the record was written, wall-clock nanoseconds since the Unix epoch
        bool has_report_position{false}; ///< for a report: where it stands in the reports its matching engine sent
        EngineReportPosition report_position{};
        std::string_view sender_comp_id; ///< for a member's command, and a report to a member: the member's comp id; empty otherwise
        /// for a report: whether it says that a refused cancel's order may be sent another
        bool order_takes_another_cancel{false};
    };

    /// What noting a record changed.
    struct Noted {
        bool halt_changed{false};     ///< whether trading is halted changed
        bool phase_changed{false};    ///< the phase or the trading day changed
        bool schedule_changed{false}; ///< a TradingSchedule was noted
        bool void_added{false};       ///< a void not held before
        bool firm_counted{false};     ///< something counted against the member's firm's share, as firm says
        FirmShares::Noted firm{};     ///< what the count did to the firm, when firm_counted
    };

    explicit VenueStateFromTheWal(pubsub_itc_fw::QuillLogger& logger) : logger_(logger) {}

    /// Counts each member's new order noted from now on, and each refused cancel whose order may be sent another, against
    /// its firm's share in @p shares, which must outlive this
    /// (docs/availability/the_record_of_commands_never_stops_trading.md, section 5).
    void count_new_orders_in(FirmShares& shares) {
        firm_shares_ = &shares;
    }

    /// Notes what the record numbered @p seq_no says, held in the way @p how says.
    Noted note_record(int64_t seq_no, const Record& record, How how);

    /// The record numbered @p seq_no did not decode as an envelope; read when the WAL was opened, that is said at Error.
    void record_did_not_decode(int64_t seq_no, How how);

    /// Records after @p seq_no have been discarded from the WAL. @return Whether whether trading is halted changed.
    bool discard_after(int64_t seq_no);

    [[nodiscard]] const TradingHaltState& trading_halt() const {
        return trading_halt_;
    }
    /// The trading day and the phase.
    [[nodiscard]] const TradingPhaseState& trading_phase() const {
        return trading_phase_;
    }
    /// The day's schedule.
    [[nodiscard]] const TradingScheduleState& trading_schedule() const {
        return trading_schedule_;
    }
    /// Whether the WAL holds a start of day.
    [[nodiscard]] bool trading_day_started() const {
        return trading_phase_.started();
    }
    /// The trading day, as the number yyyymmdd; zero while the WAL holds no start of day.
    [[nodiscard]] int32_t trading_day() const {
        return trading_phase_.trading_day();
    }
    [[nodiscard]] const fix_common::VoidedCommandList& voids() const {
        return voids_;
    }
    /// The cancels on disconnect the WAL says are waiting to be carried out (SessionEnded, SessionEndWithdrawn and
    /// CancelSessionOrders records).
    [[nodiscard]] const SessionCancelsPending& session_cancels() const {
        return session_cancels_;
    }
    /// The session bound again, so it no longer counts as ended (SessionCancelsPending::bound_again).
    void session_bound_again(const fix_common::SessionIdentity& identity) {
        session_cancels_.bound_again(identity);
    }

    /// The highest command any report in the WAL answers.
    [[nodiscard]] int64_t highest_command_answered() const {
        return highest_command_answered_;
    }

    /**
     * @brief Where the latest execution report in the WAL is: the record with the highest sequence number of the kind the
     *        execution_reports topic carries.
     *
     * Records are noted in the order of their sequence numbers, so the latest report noted is the latest in the WAL. When
     * records are discarded from the end of the WAL and the latest report is among them, the one before it cannot be found
     * without reading the WAL again, so the answer is then unknown until the next report is noted, which is again the latest.
     *
     * @return The sequence number; 0 when the WAL holds no execution report; nothing when it is not known.
     */
    [[nodiscard]] std::optional<int64_t> last_execution_report_seq_no() const {
        if (!last_execution_report_known_) {
            return std::nullopt;
        }
        return last_execution_report_seq_no_;
    }

    /// The latest of the matching engine's reports in the WAL, by the engine's epoch and its number for the report; none
    /// when the WAL holds no numbered report. Every report the engine sent before it, under the same epoch, is in the WAL
    /// too, because the engine sends its reports in the order it numbers them and the sequencer writes them as they come.
    [[nodiscard]] const std::optional<EngineReportPosition>& latest_engine_report() const {
        return latest_engine_report_;
    }

    /// Whether the engines are owed the voids, once the record of the latest void written as leader is committed through
    /// @p committed_through; if they are, they are owed them no more.
    [[nodiscard]] bool take_voids_due(int64_t committed_through);

  private:
    bool note_void(int64_t seq_no, const Record& record);
    void note_technical_event(int64_t seq_no, const Record& record, Noted& noted);
    void note_session_cancel(int64_t seq_no, const Record& record);
    void note_trading_schedule(int64_t seq_no, const Record& record, Noted& noted);
    // Takes each firm's share and each comp id's firm from the day's FirmSharesForTheDay record.
    void note_firm_shares(int64_t seq_no, const Record& record);
    // Applies an operator's change of one firm's share for the day, from a FirmShareChanged record.
    void note_firm_share_changed(int64_t seq_no, const Record& record);

    pubsub_itc_fw::QuillLogger& logger_;
    TradingHaltState trading_halt_;
    TradingPhaseState trading_phase_;
    TradingScheduleState trading_schedule_;
    fix_common::VoidedCommandList voids_;
    // The position of a void written as leader and not yet sent to the engines; zero when there is none.
    int64_t void_awaiting_commit_{0};
    int64_t highest_command_answered_{0};
    std::optional<EngineReportPosition> latest_engine_report_;
    // The position in the WAL of the record holding latest_engine_report_.
    int64_t latest_engine_report_seq_no_{0};
    // The sequence number of the latest execution report in the WAL, 0 for none, and whether it is known: it is not after a
    // discard that removed it, until the next report is noted (last_execution_report_seq_no()).
    int64_t last_execution_report_seq_no_{0};
    bool last_execution_report_known_{true};
    SessionCancelsPending session_cancels_;
    // Scratch space for decoding a void, a TechnicalEvent or a TradingSchedule. A record of the sequencer's own is small, and decoding one
    // needs no more space than this.
    std::vector<uint8_t> decode_arena_ = std::vector<uint8_t>(1024);
    // Where each member's new order is counted against its firm's share; none until count_new_orders_in() is called.
    FirmShares* firm_shares_{nullptr};
    // Space for decoding the day's FirmSharesForTheDay, which names every comp id; grown when a record needs more, once a day.
    std::vector<uint8_t> firm_shares_arena_ = std::vector<uint8_t>(4096);
};

} // namespaces
