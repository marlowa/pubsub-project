#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint> // IWYU pragma: keep
#include <functional>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <pubsub_itc_fw/QuillLogger.hpp>

#include <fix_orders.hpp>
#include <matching_engine_test_events.hpp>
#include <venue_messages.hpp>

#include "OrderBook.hpp"
#include "OrderEntry.hpp"
#include "ReportIdentifiers.hpp"
#include "SessionIdentity.hpp"
#include "UnreadableCommand.hpp"
#include "VoidedCommandList.hpp"

namespace matching_engine {

/**
 * @brief Whether a report repeats one whose subject the member may already have been told about.
 *
 * Carried to the gateway on the report's envelope and written there as PossResend (tag 97). Every
 * report produced by a catch-up is marked as a possible repeat, because nothing in the record says
 * whether an earlier engine reported it already. See R-0122.
 */
enum class ReportIsRepeat : uint8_t { no, yes };

/**
 * @brief Whether a command is being applied as it arrives or as part of catching up from the sequencer's WAL.
 *
 * A command is applied by the same code whichever it is, so that the book and the reports are the same.
 * These are the only differences. A command applied live is checked against the order of sequence
 * numbers; a new order it puts on the book is counted as processed. A command applied during a catch-up is not checked against the order of sequence numbers,
 * whose records are below the position by construction, and its reports are marked as possible repeats.
 * A command a catch-up delivers that this engine has already acted on, by its sequence number, is not
 * applied again. A new order is refused while trading is halted whichever way it arrives, because the
 * halt is set by a command at a position in the WAL, and an engine catching up meets it at the same
 * position as the engine that applied it live.
 */
enum class CommandSource : uint8_t { live, catch_up };

/**
 * @brief Where the state machine's results go: the reports it produces, and what became of each command.
 *
 * MatchingEngineThread implements it, sending the reports to the sequencers, or keeping them while it follows the
 * WAL. A unit test implements it by recording what it is given. Every call is made
 * synchronously, from within the call to the state machine that caused it, and every string view it
 * is given is valid only for the duration of the call.
 */
class MatchingEngineOutputsInterface {
  public:
    virtual ~MatchingEngineOutputsInterface() = default;

    /**
     * @brief An execution report to send to the member whose order it concerns.
     * @param[in] report      The report. Its string fields point into buffers that end with the call.
     * @param[in] produced_by The sequence number of the command being applied when the report was produced. Never zero:
     *                        every report is produced by applying a command.
     * @param[in] answers     The sequence number of the command the report answers, which is the same command for a
     *                        report of a member's order or cancel, or 0 for a report that answers no member's command,
     *                        such as a cancel of the orders of a session that has not come back. The sequencer routes a
     *                        report by it.
     * @param[in] session     The session that placed the order the report concerns.
     * @param[in] repeat      Whether it may repeat a report an earlier engine sent.
     */
    virtual void send_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t produced_by, int64_t answers, const fix_common::SessionIdentity& session,
                             ReportIsRepeat repeat) = 0;

    /**
     * @brief What became of an order or a cancel, for a test that asked to be told.
     * @param[in] session         The session that sent it.
     * @param[in] cl_ord_id       Its ClOrdID.
     * @param[in] outcome         What was done with it.
     * @param[in] repeat          Whether it was applied during a catch-up.
     * @param[in] sequence_number Its sequence number.
     * @param[in] orig_cl_ord_id  For a cancel, the ClOrdID of the order it names; empty for a new order.
     */
    virtual void order_outcome(const fix_common::SessionIdentity& session, std::string_view cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind outcome,
                               ReportIsRepeat repeat, int64_t sequence_number, std::string_view orig_cl_ord_id) = 0;

    /// A live order was accepted onto the book. Called once for each.
    virtual void order_accepted() = 0;

    /// A new order refused because the open-order region is full, on the live path only.
    virtual void order_refused_for_a_full_book() = 0;
};

/**
 * @brief The matching engine's handling of commands, apart from its connections, its lease agent and its timers.
 *
 * Given a command, with its sequence number, the time the venue took it and the session that sent it,
 * the state machine changes the book and produces the execution reports, and it does nothing else. It
 * reads no clock, opens no connection and keeps no timer: the caller supplies the time, and the
 * results go to a MatchingEngineOutputsInterface. That is what lets it be tested on its own, and it is
 * what shows that the engine is deterministic (docs/availability/deterministic_matching_engine.md,
 * section 7.1).
 *
 * It does not own the book. The book is a region of mapped memory whose opening, recovery and
 * liveness mark belong to the engine's start-up and timers, so MatchingEngineThread owns it and the
 * state machine is given a reference. It is given the maker of identifiers too, which holds the
 * secret the engine read at start-up. Every OrderID and ExecID it produces is made from the
 * position of a command in the WAL, with keys derived from the trading date the command carries
 * (docs/availability/deterministic_matching_engine.md, section 3). What the state machine owns is
 * what only the handling of commands uses: the highest sequence number acted on, and whether
 * trading is halted.
 *
 * Not thread-safe. It belongs to the matching engine's thread, as the book does.
 */
class MatchingEngineStateMachine {
  public:
    /**
     * @param[in,out] book        The book the commands are applied to. Must outlive this object.
     * @param[in,out] identifiers What makes the OrderID and ExecID values. Must outlive this object.
     * @param[in,out] outputs     Where the reports and the changes to the book go. Must outlive this object.
     * @param[in]     logger      Where to log. Must outlive this object.
     */
    MatchingEngineStateMachine(OrderBook& book, ReportIdentifiers& identifiers, MatchingEngineOutputsInterface& outputs, pubsub_itc_fw::QuillLogger& logger);

    MatchingEngineStateMachine(const MatchingEngineStateMachine&) = delete;
    MatchingEngineStateMachine& operator=(const MatchingEngineStateMachine&) = delete;

    /**
     * @brief Applies a new order.
     *
     * The order is refused if it carries no time or no trading date, if its ClOrdID is longer than the book's key holds,
     * if the session already has an open order with that ClOrdID, or if the book's region is full, and
     * applied live it is refused too if its sequence number is not above the highest acted on or while
     * trading is halted; otherwise it is put on the book and acknowledged. The differences between live
     * and a catch-up are those of CommandSource. The book is published to the order's sequence number
     * once its report has been sent: live, only when the order was put on the book; during a catch-up,
     * after every command.
     *
     * A failure while the order is applied, a C++ exception thrown by anything it reaches, costs this
     * order and not the engine. Where the order had not yet changed the book or been answered, it is
     * rejected to its member as one the venue could not process; where it had, it stands as far as it
     * went and nothing more is sent. Either way the failure is reported at Error with the sequence
     * number, and the next command is applied as usual (docs/availability/deterministic_matching_engine.md,
     * section 6).
     *
     * @param[in] view            The order.
     * @param[in] sequence_number Its sequence number in the sequencer's WAL.
     * @param[in] transact_time   The time the sequencer took it, in nanoseconds since the epoch, from its WAL record,
     *                            written on every report. Zero means the record carries no time, which is a defect in
     *                            the sequencer, and the command is refused.
     * @param[in] trading_date    The trading date its WAL record carries, as the number yyyymmdd, which the keys of the
     *                            identifiers are derived from. Zero means the record carries none, which is a defect in
     *                            the sequencer, and the command is refused.
     * @param[in] session         The session that placed it, which with the ClOrdID identifies it on the book.
     * @param[in] source          Whether it is applied live or during a catch-up.
     */
    void apply_new_order(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                         const fix_common::SessionIdentity& session, CommandSource source);

    /**
     * @brief Applies a request to cancel an order.
     *
     * The request is refused if it carries no time or no trading date, if its ClOrdID or OrigClOrdID is longer than the
     * book's key holds, or if the book holds no such order, and applied live it is refused too if its
     * sequence number is not above the highest acted on; otherwise the order is taken off the book and
     * the cancel reported, describing the order from what the book held. The differences between live
     * and a catch-up are those of CommandSource.
     *
     * A failure while it is applied is dealt with as for apply_new_order.
     *
     * Parameters as for apply_new_order.
     */
    void apply_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                      const fix_common::SessionIdentity& session, CommandSource source);

    /**
     * @brief Refuses a member's new order or cancel whose WAL record the engine could not decode.
     *
     * The command changes nothing on the book. It is answered with a refusal carrying what the engine can trust of it
     * (UnreadableCommand.hpp), and it counts as acted on, as any other refusal does, so that the engine goes on to the
     * commands after it. A refused cancel carries an OrigClOrdID, "NONE" where the envelope has none, so that each
     * gateway sends it to the member as an OrderCancelReject. A catch-up does not refuse again a command it has
     * already acted on, and marks its refusal as a possible repeat, as it does every report.
     *
     * @param[in] command         What the engine can trust of the command.
     * @param[in] sequence_number Its sequence number.
     * @param[in] transact_time   The time the sequencer took it, from its WAL record, written on the refusal.
     * @param[in] trading_date    The trading date its WAL record carries, as the number yyyymmdd.
     * @param[in] session         The session that sent it, from its WAL record.
     * @param[in] source          Whether it is applied live or during a catch-up.
     */
    void refuse_unreadable_command(const UnreadableCommand& command, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                                   const fix_common::SessionIdentity& session, CommandSource source);

    /**
     * @brief Passes over one of the venue's own commands, such as a CancelBook, whose WAL record the engine could not
     * decode.
     *
     * No member sent it, so there is nobody to refuse it to. It counts as acted on, so that the engine goes on to the
     * commands after it, and it is reported at Error, because only the venue's own software writes such a command.
     *
     * @param[in] sequence_number Its sequence number.
     * @param[in] pdu_id          The kind of command its envelope says it is, for the report.
     * @param[in] source          Whether it is applied live or during a catch-up.
     */
    void pass_over_unreadable_command(int64_t sequence_number, int16_t pdu_id, CommandSource source);

    /// What a CancelBook command did.
    struct BookCancelledByCommand {
        bool applied{false};     ///< false when the command was not applied: one a catch-up delivers again, or out of sequence
        bool finished{true};     ///< false when its cancels go on in pieces, by continue_cancel(); the counts are then not yet final
        int64_t open_orders{0};  ///< how many orders the book held when the command was applied
        int64_t reports_sent{0}; ///< how many orders were cancelled, each with a report
        int64_t orders_kept{0};  ///< how many orders, placed after the command's position, stay on the book
    };

    /**
     * @brief Applies a CancelBook command from the WAL: cancels every order placed at or before its position, in the
     * order they were placed, reporting each to the member that placed it. Orders placed after the position stay.
     *
     * A command, not a decision of this engine's, so every engine that applies the WAL cancels the same orders with the
     * same reports, including one that catches up later (docs/availability/deterministic_matching_engine.md, section 4).
     * Each report's ExecID is made from the command's sequence number and the report's place, from 0; the reports are
     * handed to the outputs with sequence number 0, so that the sequencer routes each by the session on its envelope.
     * The book is published to the command's sequence number afterwards.
     *
     * A command at or below the highest acted on is not applied: during a catch-up because it was applied already, and
     * live because the WAL the engine acted on and the one now sending disagree, as for an order. A command without a
     * time or a trading date is a defect in the sequencer; it is applied all the same, with what it carries, because it
     * has no member to refuse it to, and reported at Error.
     *
     * It never halts trading. When the venue halts because no engine could be trading within the longest recovery it
     * does by itself, a TechnicalEvent that halts follows the command (docs/availability/voided_commands.md, section 5.3).
     *
     * @param[in] orders_placed_through   The command's position: orders placed at or before it are cancelled.
     * @param[in] sequence_number         The command's sequence number.
     * @param[in] transact_time           The time the sequencer recorded for it, written on every report.
     * @param[in] trading_date            The trading date it carries.
     * @param[in] source                  Whether it is applied live or during a catch-up.
     * @return What it did.
     */
    BookCancelledByCommand apply_cancel_book(int64_t orders_placed_through, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                                             CommandSource source);

    /// What a CancelSessionOrders command did.
    struct SessionOrdersCancelled {
        bool applied{false};         ///< whether it was applied: false for one passed over or refused
        bool finished{true};         ///< false when its cancels go on in pieces, by continue_cancel(); the counts are then not yet final
        int64_t orders_cancelled{0}; ///< how many of the session's orders this command cancelled, each with a report
        /// Whether it cancelled fewer orders than it might have, so that no further command follows it for the session.
        bool none_left{false};
        /// How many this process has cancelled by this command and those before it for the same end of the session.
        int64_t cancelled_in_all{0};
    };

    /// What a CancelSessionOrders command asks for.
    struct SessionCancel {
        fix_common::SessionIdentity session; ///< the session whose orders are cancelled
        int64_t orders_placed_through{0};    ///< orders placed after this sequence number are left; the first command carries its own number
        int32_t most_orders{1};              ///< the most orders the command cancels
    };

    /**
     * @brief Applies a CancelSessionOrders command from the WAL: cancels the session's resting orders placed at or before
     * the position the command states, except a GoodTillCancel or GoodTillDate order, in the order they were placed and at
     * most as many as the command allows, reporting each to the member and, for a listed comp id, as an OrderOutcome of
     * Cancelled named by the order's own ClOrdID.
     *
     * The orders are found by walking the whole book, once, for the first command of a session's cancel. What is left for
     * the commands that follow is kept in this process's memory, and each order is looked at again before it is cancelled,
     * because other commands are applied in between. A process that did not apply the first command finds the orders by
     * walking the book itself, and finds the same ones: an order placed by then can only leave the book.
     *
     * Written by the leading sequencer when a member's grace period after its connection ended runs out
     * (docs/availability/cancel_on_disconnect_where_the_orders_are.md). As for CancelBook: a command, so every engine that
     * applies the WAL cancels the same orders with the same reports; each ExecID is made from the command's sequence
     * number and the report's place; the book is published to the command's sequence number; and a command at or below
     * the highest acted on is not applied.
     *
     * @param[in] cancel          What the command asks for.
     * @param[in] sequence_number The command's sequence number.
     * @param[in] transact_time   The time the sequencer recorded for it, written on every report.
     * @param[in] trading_date    The trading date it carries.
     * @param[in] source          Whether it is applied live or during a catch-up.
     * @return What it did.
     */
    SessionOrdersCancelled apply_cancel_session_orders(const SessionCancel& cancel, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                                                       CommandSource source);

    /// What a TechnicalEvent command did.
    struct TechnicalEventApplied {
        bool applied{false};         ///< false when the command was not applied: one a catch-up delivers again, out of sequence, or for an older day
        bool finished{true};         ///< false when the close's cancels go on in pieces, by continue_cancel(); the count is then not yet final
        bool halt_changed{false};    ///< true when it halted trading that was not halted, or lifted a halt
        int64_t orders_cancelled{0}; ///< how many orders it cancelled, each with a report: only an event in the closed phase cancels any
    };

    /**
     * @brief Applies a TechnicalEvent command from the WAL: the venue's phase, whether trading is halted, and the trading
     * day (docs/venue/trading_phases.md).
     *
     * The event says the state the venue is now in, so the engine takes whether it is halted from it, whatever it was
     * before. While halted, every live new order is refused and every cancel is still carried out.
     *
     * An event in the closed phase cancels every order on the book, in the order they were placed, reporting each to the
     * member that placed it (docs/venue/trading_day_plan.md, section 2.4). Each report answers the event: it is sent with
     * the event's sequence number, so that the sequencer records it in the WAL as answering the close, and its ExecID is
     * made from that number and the report's place, from 0, as for CancelBook. The first event in the closed phase is the
     * close; any later one, such as a halt declared after the close, finds the book empty, because the sequencer accepts
     * no member's command after the close. The engine does not otherwise act on the phase: the sequencer refuses the
     * commands a phase does not allow, so the engine treats pre-open like open, which is right for a venue that does no
     * matching.
     *
     * An event whose trading day is older than the trading date of the record that carries it is refused and reported
     * at Error, so that a halt declared for one day cannot stop trading on a later one. A command at or below the
     * highest acted on is not applied, as for CancelBook. Apart from the close's cancels, nothing is sent to any member.
     *
     * @param[in] view            The event.
     * @param[in] sequence_number The command's sequence number.
     * @param[in] transact_time   The time the sequencer recorded for it, written on every report of a cancel it makes.
     * @param[in] trading_date    The trading date of the record that carries it.
     * @param[in] source          Whether it is applied live or during a catch-up.
     * @return What it did.
     */
    TechnicalEventApplied apply_technical_event(const pubsub_itc_fw_app::TechnicalEventView& view, int64_t sequence_number, int64_t transact_time,
                                                int32_t trading_date, CommandSource source);

    /// What learning of a void meant for this engine. See learn_void.
    enum class VoidLearned : uint8_t {
        already_known,       ///< it was in the list already, or an earlier process with this region was told of it
        before_its_commands, ///< new, and this engine has applied none of the commands it names
        after_applying_some  ///< new, and this engine has applied commands at or beyond the first it names
    };

    /**
     * @brief Adds a void to the ones this engine knows of, so that it answers each command the void names with a
     * rejection instead of applying it (docs/availability/voided_commands.md, section 3).
     *
     * The leading sequencer sends every engine the voids in its WAL before each catch-up and whenever it writes one, so an
     * engine is told of a void before it reaches the commands the void names. If it has already applied a command at or
     * beyond the first it names, it cannot undo it: its book now differs from the one every engine told in time builds,
     * and the result says so, for the caller to stop this engine leading (section 3.4). The position of the latest void
     * this engine is told of is recorded in the region, so that an engine that restarts from the region can tell a void
     * it acted on before it died from one that is new to it.
     *
     * @param[in] voided The void.
     * @return What it meant for this engine.
     */
    VoidLearned learn_void(const fix_common::VoidedRange& voided);

    /// What applying a VoidCommands record did.
    struct VoidCommandsApplied {
        bool applied{false};          ///< false when the record was not applied: one a catch-up delivers again, or out of sequence
        bool learned_too_late{false}; ///< true when this engine was not told of the void before it reached the commands it names
    };

    /**
     * @brief Applies a VoidCommands record from the WAL.
     *
     * It changes nothing and answers nothing: an engine told of the void in time has already answered each command it
     * names. It checks that this engine was told in time; one that was not has applied the commands, and the result says
     * so, as learn_void does. The book is published to the record's sequence number. A record at or below the highest
     * acted on is not applied, as for CancelBook.
     *
     * @param[in] view            The record's command.
     * @param[in] sequence_number Its sequence number.
     * @param[in] source          Whether it is applied live or during a catch-up.
     * @return What it did.
     */
    VoidCommandsApplied apply_void_commands(const pubsub_itc_fw_app::VoidCommandsView& view, int64_t sequence_number, CommandSource source);

    /// The voids this engine has been told of.
    [[nodiscard]] const fix_common::VoidedCommandList& voids() const {
        return voids_;
    }

    /// Whether trading is halted. Kept in the region with the orders, so it is as the commands left it.
    [[nodiscard]] bool halted() const {
        return book_.halted();
    }

    /**
     * @brief Tells the state machine that a catch-up has brought the book to a sequence number, so that a live
     * command at or below it is refused as out of sequence.
     * @param[in] sequence_number The last sequence number the catch-up applied.
     */
    void note_caught_up_to(int64_t sequence_number);

    /// The highest sequence number of any command applied, live or by a catch-up, or the position a completed catch-up
    /// brought the book to, whichever is higher.
    [[nodiscard]] int64_t highest_applied() const {
        return highest_applied_seq_no_;
    }

    /// The most orders a command that cancels many orders (CancelBook, CancelSessionOrders, the close) cancels before it
    /// returns, leaving the rest to continue_cancel() (docs/availability/pacing_the_engines_reports.md, section 7).
    static constexpr size_t orders_per_piece = 2000;
    /// The most messages one cancelled order causes on a connection for reports: its execution report and, for a cancel
    /// of a session's orders, its outcome.
    static constexpr size_t sends_per_order_cancelled = 2;

    /// Sets how many orders a piece holds, in place of orders_per_piece, so that a test can cancel in pieces with few
    /// orders. At least one.
    void set_orders_per_piece(size_t orders);

    /// Whether a command that cancels many orders has more pieces to carry out. While it has, no other command may be
    /// applied: one would throw PreconditionAssertion.
    [[nodiscard]] bool cancel_under_way() const {
        return cancel_under_way_.has_value();
    }

    /// What a command that cancels many orders did, once continue_cancel() has carried out its last piece. Only the
    /// result for the command it was is filled in.
    struct CancelFinished {
        enum class Command : uint8_t { cancel_book, cancel_session_orders, close };
        Command command{Command::cancel_book};
        int64_t sequence_number{0};
        fix_common::SessionIdentity session_cancelled; ///< for a cancel of a session's orders, the session
        BookCancelledByCommand book;
        SessionOrdersCancelled session;
        TechnicalEventApplied technical_event;
    };

    /**
     * @brief Carries out the next piece of the cancel under way, and, after its last piece, publishes the book to the
     *        command's sequence number.
     *
     * Each order is cancelled, and its report sent with the same ExecID, as one call would: the place of a report among
     * the command's reports is counted across the pieces. Nothing else may change the book between the pieces.
     *
     * @return What the command did, once this was its last piece; nothing while more pieces remain. Throws
     *         PreconditionAssertion when no cancel is under way.
     */
    std::optional<CancelFinished> continue_cancel();

  private:
    // Whether a report of a cancel made by a command of the sequencer's own names that command as the one it answers.
    enum class AnswersTheCommand : uint8_t { no, yes };
    // Reports an order cancelled by a command of the sequencer's own (CancelBook, CancelSessionOrders, the close): its
    // ExecID from the command's sequence number and the report's place, from 0. Sent with sequence number 0 unless
    // @p answers says the report answers the command, when it is sent with the command's sequence number; either way the
    // sequencer routes it by the session on its envelope, because no member placed the command.
    void send_cancel_by_command(const OrderEntry& entry, int64_t sequence_number, int64_t place, int64_t transact_time, ReportIsRepeat repeat,
                                AnswersTheCommand answers = AnswersTheCommand::no);

    // A command that cancels many orders, between its pieces: the orders it chose, how many it has cancelled, and what its
    // last piece needs to publish the book and say what it did.
    struct CancelUnderWay {
        CancelFinished::Command command{CancelFinished::Command::cancel_book};
        int64_t sequence_number{0};
        int64_t transact_time{0};
        bool live{true};
        AnswersTheCommand answers{AnswersTheCommand::no};
        fix_common::SessionIdentity session;
        size_t most_orders{0}; // for a cancel of a session's orders, the most the command cancels
        OrderBook::ChosenOrders chosen;
        size_t next{0};
        // For the last piece's log and result.
        int64_t open_orders{0};
        int64_t orders_placed_through{0};
        TechnicalEventApplied technical_event;
        pubsub_itc_fw_app::TradingPhase phase{};
        int32_t trading_day{0};
        bool halted{false};
        pubsub_itc_fw_app::TechnicalEventReason reason{};
    };

    // Starts the cancel @p under_way describes and carries out its first piece. Returns what it did when that was its
    // last; otherwise keeps it in cancel_under_way_ and returns nothing.
    std::optional<CancelFinished> start_cancel(CancelUnderWay under_way);
    // Cancels the next piece of @p under_way's orders.
    void cancel_piece(CancelUnderWay& under_way);
    // Publishes the book to the command's sequence number, says what the command did, and returns it.
    CancelFinished finish_cancel(const CancelUnderWay& under_way);
    // Throws PreconditionAssertion when a cancel is under way, naming the command that was to be applied.
    void refuse_while_a_cancel_is_under_way(const char* command, int64_t sequence_number) const;
    // Answers a new order or a cancel that a void names, with a rejection saying why, in place of applying it.
    void refuse_voided_order(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                             const fix_common::SessionIdentity& session, const fix_common::VoidedRange& voided, ReportIsRepeat repeat);
    void refuse_voided_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                              const fix_common::SessionIdentity& session, const fix_common::VoidedRange& voided, ReportIsRepeat repeat);

    // Halts trading, without answering, for a command whose sequence number an identifier cannot hold.
    void refuse_to_name(int64_t sequence_number);

    // Records whether trading is halted, before the command's position is published.
    void set_halted(TradingHalted halted);

    // The work of apply_new_order and apply_cancel, which catch what it throws.
    void apply_new_order_unguarded(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                                   const fix_common::SessionIdentity& session, CommandSource source);
    void apply_cancel_unguarded(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                                const fix_common::SessionIdentity& session, CommandSource source);

    // Starts the count of what one command has done, which after_failure reads.
    void begin_command();

    // Sends a report produced by a command, counting it.
    void send_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t sequence_number, const fix_common::SessionIdentity& session,
                     ReportIsRepeat repeat);

    /**
     * @brief Deals with a failure while one command was applied: rejects the command to its member if it had changed
     * nothing and answered nothing, and reports the failure at Error either way.
     *
     * @param[in] sequence_number The command's sequence number.
     * @param[in] source          Whether it was applied live or during a catch-up.
     * @param[in] what            What failed.
     * @param[in] send_rejection  Sends the rejection, given a buffer for its ExecID, which outlives the call.
     */
    void after_failure(int64_t sequence_number, CommandSource source, const char* what, const std::function<void(ReportIdentifiers::Buffer&)>& send_rejection);

    /// A field of a new order longer than the book's entry holds: its FIX name, its length, and the limit. No name when
    /// every field fits.
    struct OverLongField {
        const char* name{nullptr};
        size_t length{0};
        size_t limit{0};
    };

    /// The first field of @p view longer than the book's entry holds: ClOrdID, Symbol, OrderQty or Price, in that order.
    [[nodiscard]] static OverLongField over_long_field(const pubsub_itc_fw_app::NewOrderSingleView& view);

    /**
     * @brief Refuses a new order with a field longer than the book's entry holds, rather than storing it cut short.
     *
     * Sends a rejected report naming the field and the limit. During a catch-up the report is marked as a
     * possible repeat, as every report a catch-up sends is (R-0122).
     *
     * @param[in] view            The order.
     * @param[in] over_long       The field that is too long, from over_long_field.
     * @param[in] sequence_number Its sequence number.
     * @param[in] transact_time   The time the venue took it.
     * @param[in] session         The session that placed it.
     * @param[in] repeat          Whether the report may repeat one an earlier engine sent.
     */
    void refuse_over_long_order(const pubsub_itc_fw_app::NewOrderSingleView& view, const OverLongField& over_long, int64_t sequence_number,
                                int64_t transact_time, const fix_common::SessionIdentity& session, ReportIsRepeat repeat);

    /**
     * @brief Refuses a request to cancel whose ClOrdID or OrigClOrdID is longer than the book's key holds.
     *
     * The rejected report carries the OrigClOrdID, so each gateway sends it to the member as an
     * OrderCancelReject (R-0151). The book never holds an order with an identifier that long,
     * so there is no order to report the status of.
     *
     * Parameters as for refuse_over_long_order.
     */
    void refuse_over_long_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                 const fix_common::SessionIdentity& session, ReportIsRepeat repeat);

    /**
     * @brief Fills in what a report refusing a request to cancel says of the order the request named: its OrderID, its
     *        status and its open quantity, as the book holds them (R-0151).
     *
     * An order the book holds is New. One it does not hold is reported as Rejected, with the OrderID "NONE" and nothing open.
     * The sequencer takes another cancel for an order only if the refusal says that the order is New
     * (docs/availability/another_cancel_after_a_refusal.md).
     *
     * @param[out] report          The report; the three fields are set, and the OrderID points into @p order_id_buffer.
     * @param[in]  orig_cl_ord_id  The ClOrdID of the order, as the request gave it.
     * @param[in]  session         The session that sent the request.
     * @param[out] order_id_buffer Where the OrderID is written; it must outlive the sending of @p report.
     */
    void describe_order_named(pubsub_itc_fw_app::ExecutionReport& report, std::string_view orig_cl_ord_id, const fix_common::SessionIdentity& session,
                              ReportIdentifiers::Buffer& order_id_buffer);

    /**
     * @brief Refuses a request to cancel whose Symbol or Side is not that of the order it names, and leaves the order open (R-0236).
     *
     * A disagreement suggests that the member named the wrong order, and a cancel cannot be undone. The report carries the
     * order's identifier and its status, and the OrigClOrdID, so each gateway sends it to the member as an OrderCancelReject
     * that says the order is still open (R-0151).
     *
     * @param[in] view            The request.
     * @param[in] entry           The order it names, as the book holds it.
     * @param[in] sequence_number The request's sequence number.
     * @param[in] transact_time   The time the venue took it.
     * @param[in] session         The session that sent it.
     * @param[in] repeat          Whether the report may repeat one an earlier engine sent.
     */
    void refuse_mismatched_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, const OrderEntry& entry, int64_t sequence_number,
                                  int64_t transact_time, const fix_common::SessionIdentity& session, ReportIsRepeat repeat);

    /**
     * @brief Whether a live order or cancel carries a sequence number at or below one already acted on.
     *
     * The sequence numbers the leading sequencer sends only go forward, so one that does not means
     * the record the engine has acted on and the WAL of the sequencer now leading disagree. The engine
     * refuses such a command, answering the member, rather than acting on it and holding a book that
     * silently disagrees with the record. Never asked during a catch-up, whose records are below the
     * position by construction. See docs/availability/change_of_sequencer_leader.md, part 4.2.
     *
     * Raises highest_applied_seq_no_ to sequence_number when it returns false.
     */
    [[nodiscard]] bool sequence_goes_backwards(int64_t sequence_number);

    /**
     * @brief Whether a command delivered by a catch-up is one this engine has already applied, and so is not applied again.
     *
     * True when its sequence number is at or below the highest applied, live or by a catch-up, complete or not. When it
     * is false, the command is about to be applied, and its sequence number becomes the highest applied. Every command is
     * applied once, in the order of its sequence number, whichever way it arrives (BUG-0212).
     */
    [[nodiscard]] bool applied_before(int64_t sequence_number);

    // Publishes the book to a refused command's sequence number during a catch-up, and not live. See the definition for why.
    void publish_after_refusal(int64_t sequence_number, CommandSource source);

    /**
     * @brief Refuses a new order whose WAL record carries no time or no trading date, which is a defect in the sequencer.
     *
     * The report's TransactTime is what the command carried, zero where it carried no time, so that
     * every engine and every replay produce the same report.
     *
     * @param[in] view            The order.
     * @param[in] sequence_number Its sequence number.
     * @param[in] transact_time   The time it carried, zero if none.
     * @param[in] session         The session that placed it.
     * @param[in] repeat          Whether the report may repeat one an earlier engine sent.
     */
    void refuse_order_without_time(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                   const fix_common::SessionIdentity& session, ReportIsRepeat repeat);

    /**
     * @brief Refuses a request to cancel whose WAL record carries no time or no trading date. The report carries the
     * OrigClOrdID, so each gateway sends it as an OrderCancelReject.
     *
     * Parameters as for refuse_order_without_time.
     */
    void refuse_cancel_without_time(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                    const fix_common::SessionIdentity& session, ReportIsRepeat repeat);

    // The work of refuse_unreadable_command, which catches what it throws.
    void refuse_unreadable_command_unguarded(const UnreadableCommand& command, int64_t sequence_number, int64_t transact_time, int32_t trading_date,
                                             const fix_common::SessionIdentity& session, CommandSource source);

    /**
     * @brief Sends the refusal of a command the engine could not decode.
     *
     * @param[in] command         What the engine can trust of the command.
     * @param[in] sequence_number Its sequence number, from which the refusal's ExecID is made.
     * @param[in] transact_time   The time it carried.
     * @param[in] session         The session that sent it.
     * @param[in] repeat          Whether the refusal may repeat one an earlier engine sent.
     * @param[out] exec_id_buffer Holds the refusal's ExecID while it is sent.
     */
    void send_unreadable_refusal(const UnreadableCommand& command, int64_t sequence_number, int64_t transact_time, const fix_common::SessionIdentity& session,
                                 ReportIsRepeat repeat, ReportIdentifiers::Buffer& exec_id_buffer);

    /**
     * @brief Refuses a new order whose sequence number is not above the last the engine acted on.
     *
     * Its ExecID is made from its sequence number, as every report's is, so where the engine has already
     * answered a command with that number the two reports share an ExecID. That follows from the WAL the
     * engine acted on and the WAL of the sequencer now leading disagreeing, which is the defect this
     * refusal reports, and no identifier made from the position could avoid it.
     *
     * Parameters as for refuse_over_long_order, without the repeat marking: this is only ever a live refusal.
     */
    void refuse_out_of_sequence_order(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                      const fix_common::SessionIdentity& session);

    /**
     * @brief Refuses a request to cancel whose sequence number is not above the last the engine acted on.
     *
     * The report carries the OrigClOrdID, so each gateway sends it as an OrderCancelReject.
     */
    void refuse_out_of_sequence_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                       const fix_common::SessionIdentity& session);

    OrderBook& book_;
    ReportIdentifiers& identifiers_;
    MatchingEngineOutputsInterface& outputs_;
    pubsub_itc_fw::QuillLogger& logger_;

    // The highest sequence number of any command applied, live or by a catch-up, or the position a completed catch-up
    // brought the book to, whichever is higher. See sequence_goes_backwards() and applied_before().
    int64_t highest_applied_seq_no_{0};

    // The command that cancels many orders whose pieces are not all carried out, if one is; see continue_cancel().
    std::optional<CancelUnderWay> cancel_under_way_;
    size_t orders_per_piece_{orders_per_piece};

    // The orders of a session still to be cancelled by the commands that follow the first (apply_cancel_session_orders).
    struct SessionOrdersLeft {
        int64_t placed_through{0};
        OrderBook::ChosenOrders chosen;
        size_t next{0};
        int64_t cancelled{0};
    };
    std::unordered_map<fix_common::SessionIdentity, SessionOrdersLeft, fix_common::SessionIdentityHash> session_orders_left_;

    // Takes from what is left of the session's orders those the command is to cancel.
    [[nodiscard]] OrderBook::ChosenOrders take_session_orders(const SessionCancel& cancel, int64_t sequence_number);

    // The voids this engine has been told of, by learn_void or by meeting a VoidCommands record.
    fix_common::VoidedCommandList voids_;

    // What the command being applied has done so far: how many reports it has sent, and whether it has changed the book.
    // after_failure reads them to decide whether a failure can still be answered with a rejection.
    int64_t reports_for_command_{0};
    bool book_changed_by_command_{false};

    // Reusable arena backing the echoed group element arrays of an order's acknowledgement (apply_new_order). Sized to
    // need, grown and retried, rather than a fixed size that could silently drop echoed groups.
    static constexpr size_t initial_execution_report_group_arena_size = 4096;
    static constexpr size_t max_execution_report_group_arena_size = 1U << 20; // 1 MiB sanity ceiling
    std::vector<uint8_t> execution_report_group_arena_buffer_ = std::vector<uint8_t>(initial_execution_report_group_arena_size);
};

} // namespaces
