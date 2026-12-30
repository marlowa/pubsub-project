// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "MatchingEngineStateMachine.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <optional>
#include <utility>

#include <fmt/format.h>

#include <SessionIdentity.hpp>
#include <VoidedCommandList.hpp>
#include <fix_orders.hpp>
#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <venue_messages.hpp>

#include "FixOrderLimits.hpp"
#include "OrderBook.hpp"
#include "OrderEntry.hpp"
#include "OrderKey.hpp"
#include "ReportIdentifiers.hpp"
#include "UnreadableCommand.hpp"

namespace matching_engine {

namespace {

// Copies into the report that accepts an order the fields of the order that the matching engine does not act on. The member
// can then check the order the venue holds, and the order activity recorder, which sees only the report, can publish every
// field of the order (R-0237).
void copy_terms_not_used_here(const pubsub_itc_fw_app::NewOrderSingleView& order, pubsub_itc_fw_app::ExecutionReport& report) {
    report.has_stop_px = order.has_stop_px;
    report.stop_px = order.stop_px;
    report.has_account = order.has_account;
    report.account = order.account;
    report.has_min_qty = order.has_min_qty;
    report.min_qty = order.min_qty;
    report.has_max_floor = order.has_max_floor;
    report.max_floor = order.max_floor;
    report.has_text = order.has_text;
    report.text = order.text;
    report.has_security_id = order.has_security_id;
    report.security_id = order.security_id;
    report.has_security_id_source = order.has_security_id_source;
    report.security_id_source = order.security_id_source;
    report.has_ex_destination = order.has_ex_destination;
    report.ex_destination = order.ex_destination;
    report.has_exec_inst = order.has_exec_inst;
    report.exec_inst = order.exec_inst;
}

// Echo the NoUnderlyings repeating group from a decoded NewOrderSingle onto its
// ExecutionReport. The decoded view carries UnderlyingsView elements; the ER expects
// the (field-identical) Underlyings type, so each element is copied into an array
// allocated from @p arena. The copied string_views still point into the NOS payload
// buffer, which outlives the synchronous ER encode. @p arena and the NOS payload must
// both stay alive until the ER has been encoded.
void echo_underlyings(const pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::UnderlyingsView>& source, pubsub_itc_fw::BumpAllocator& arena,
                      pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::Underlyings>& destination) {
    if (source.size == 0) {
        return;
    }
    auto* elements = arena.allocate<pubsub_itc_fw_app::Underlyings>(source.size);
    if (elements == nullptr) {
        return; // arena exhausted: leave the ER group empty rather than emit a partial one
    }
    for (size_t index = 0; index < source.size; ++index) {
        const pubsub_itc_fw_app::UnderlyingsView& in = source.data[index];
        pubsub_itc_fw_app::Underlyings& out = elements[index];
        out = pubsub_itc_fw_app::Underlyings{};
        out.has_underlying_symbol = in.has_underlying_symbol;
        out.underlying_symbol = in.underlying_symbol;
        out.has_underlying_security_id = in.has_underlying_security_id;
        out.underlying_security_id = in.underlying_security_id;
        out.has_underlying_qty = in.has_underlying_qty;
        out.underlying_qty = in.underlying_qty;
    }
    destination.data = elements;
    destination.size = source.size;
}

// Echo the NoPartyIDs group (with its nested NoPartySubIDs) from the decoded
// NewOrderSingle onto its ExecutionReport, mirroring echo_underlyings. PartyIDs carries
// a nested list, so the copy descends one level; all element arrays come from @p arena
// and the string_views point into the NOS payload -- both must outlive the ER encode.
void echo_parties(const pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::PartyIDsView>& source, pubsub_itc_fw::BumpAllocator& arena,
                  pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::PartyIDs>& destination) {
    if (source.size == 0) {
        return;
    }
    auto* elements = arena.allocate<pubsub_itc_fw_app::PartyIDs>(source.size);
    if (elements == nullptr) {
        return; // arena exhausted: leave the ER group empty rather than emit a partial one
    }
    for (size_t index = 0; index < source.size; ++index) {
        const pubsub_itc_fw_app::PartyIDsView& in = source.data[index];
        pubsub_itc_fw_app::PartyIDs& out = elements[index];
        out = pubsub_itc_fw_app::PartyIDs{};
        out.has_party_id = in.has_party_id;
        out.party_id = in.party_id;
        out.has_party_id_source = in.has_party_id_source;
        out.party_id_source = in.party_id_source;
        out.has_party_role = in.has_party_role;
        out.party_role = in.party_role;
        if (in.no_party_sub_i_ds.size == 0) {
            continue;
        }
        auto* sub_elements = arena.allocate<pubsub_itc_fw_app::PartySubIDs>(in.no_party_sub_i_ds.size);
        if (sub_elements == nullptr) {
            continue; // arena exhausted: emit the party without its sub-ids
        }
        for (size_t sub = 0; sub < in.no_party_sub_i_ds.size; ++sub) {
            const pubsub_itc_fw_app::PartySubIDsView& sub_in = in.no_party_sub_i_ds.data[sub];
            pubsub_itc_fw_app::PartySubIDs& sub_out = sub_elements[sub];
            sub_out = pubsub_itc_fw_app::PartySubIDs{};
            sub_out.has_party_sub_id = sub_in.has_party_sub_id;
            sub_out.party_sub_id = sub_in.party_sub_id;
            sub_out.has_party_sub_id_type = sub_in.has_party_sub_id_type;
            sub_out.party_sub_id_type = sub_in.party_sub_id_type;
        }
        out.no_party_sub_i_ds.data = sub_elements;
        out.no_party_sub_i_ds.size = in.no_party_sub_i_ds.size;
    }
    destination.data = elements;
    destination.size = source.size;
}

} // un-named namespace

MatchingEngineStateMachine::MatchingEngineStateMachine(OrderBook& book, ReportIdentifiers& identifiers, MatchingEngineOutputsInterface& outputs,
                                                       pubsub_itc_fw::QuillLogger& logger)
    : book_(book), identifiers_(identifiers), outputs_(outputs), logger_(logger) {}

void MatchingEngineStateMachine::note_caught_up_to(int64_t sequence_number) {
    highest_applied_seq_no_ = std::max(highest_applied_seq_no_, sequence_number);
}

void MatchingEngineStateMachine::apply_new_order(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                                 int32_t trading_date, const fix_common::SessionIdentity& session, CommandSource source) {
    refuse_while_a_cancel_is_under_way("NewOrderSingle", sequence_number);
    begin_command();
    try {
        apply_new_order_unguarded(view, sequence_number, transact_time, trading_date, session, source);
    } catch (const std::exception& error) {
        after_failure(sequence_number, source, error.what(), [&](ReportIdentifiers::Buffer& exec_id_buffer) {
            pubsub_itc_fw_app::ExecutionReport execution_report{};
            execution_report.order_id = "NONE";
            execution_report.exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
            execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
            execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
            execution_report.symbol = view.symbol;
            execution_report.side = view.side;
            execution_report.leaves_qty = "0";
            execution_report.cum_qty = "0";
            execution_report.avg_px = "0.00";
            execution_report.transact_time = transact_time;
            execution_report.has_cl_ord_id = true;
            execution_report.cl_ord_id = view.cl_ord_id;
            execution_report.has_order_qty = true;
            execution_report.order_qty = view.order_qty;
            execution_report.has_ord_rej_reason = true;
            execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
            execution_report.has_text = true;
            execution_report.text = "Venue could not process the order";
            outputs_.send_report(execution_report, sequence_number, sequence_number, session,
                                 source == CommandSource::live ? ReportIsRepeat::no : ReportIsRepeat::yes);
        });
    }
}

void MatchingEngineStateMachine::apply_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                              int32_t trading_date, const fix_common::SessionIdentity& session, CommandSource source) {
    refuse_while_a_cancel_is_under_way("OrderCancelRequest", sequence_number);
    begin_command();
    try {
        apply_cancel_unguarded(view, sequence_number, transact_time, trading_date, session, source);
    } catch (const std::exception& error) {
        after_failure(sequence_number, source, error.what(), [&](ReportIdentifiers::Buffer& exec_id_buffer) {
            pubsub_itc_fw_app::ExecutionReport execution_report{};
            ReportIdentifiers::Buffer order_id_buffer{};
            describe_order_named(execution_report, view.orig_cl_ord_id, session, order_id_buffer);
            execution_report.exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
            execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
            execution_report.symbol = view.symbol;
            execution_report.side = view.side;
            execution_report.cum_qty = "0";
            execution_report.avg_px = "0.00";
            execution_report.transact_time = transact_time;
            execution_report.has_cl_ord_id = true;
            execution_report.cl_ord_id = view.cl_ord_id;
            // Carried so the gateways send the report to the member as an OrderCancelReject.
            execution_report.has_orig_cl_ord_id = true;
            execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
            execution_report.has_order_qty = view.has_order_qty;
            execution_report.order_qty = view.order_qty;
            execution_report.has_ord_rej_reason = true;
            execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
            execution_report.has_text = true;
            execution_report.text = "Venue could not process the cancel. The order is unchanged";
            outputs_.send_report(execution_report, sequence_number, sequence_number, session,
                                 source == CommandSource::live ? ReportIsRepeat::no : ReportIsRepeat::yes);
        });
    }
}

void MatchingEngineStateMachine::refuse_unreadable_command(const UnreadableCommand& command, int64_t sequence_number, int64_t transact_time,
                                                           int32_t trading_date, const fix_common::SessionIdentity& session, CommandSource source) {
    refuse_while_a_cancel_is_under_way(command.kind == UnreadableCommand::Kind::new_order ? "NewOrderSingle" : "OrderCancelRequest", sequence_number);
    begin_command();
    try {
        refuse_unreadable_command_unguarded(command, sequence_number, transact_time, trading_date, session, source);
    } catch (const std::exception& error) {
        after_failure(sequence_number, source, error.what(), [&](ReportIdentifiers::Buffer& exec_id_buffer) {
            send_unreadable_refusal(command, sequence_number, transact_time, session, source == CommandSource::live ? ReportIsRepeat::no : ReportIsRepeat::yes,
                                    exec_id_buffer);
        });
    }
}

void MatchingEngineStateMachine::refuse_unreadable_command_unguarded(const UnreadableCommand& command, int64_t sequence_number, int64_t transact_time,
                                                                     int32_t trading_date, const fix_common::SessionIdentity& session, CommandSource source) {
    const bool live = source == CommandSource::live;
    const ReportIsRepeat repeat = live ? ReportIsRepeat::no : ReportIsRepeat::yes;
    if (!live && applied_before(sequence_number)) {
        return;
    }
    if (!ReportIdentifiers::fits(sequence_number, 0)) {
        refuse_to_name(sequence_number);
        return;
    }
    identifiers_.use_trading_date(trading_date);
    // A live command at or below the position already acted on is reported by sequence_goes_backwards. It is refused all
    // the same, because its member must be answered, but it does not move the published position.
    const bool out_of_sequence = live && sequence_goes_backwards(sequence_number);
    // Error, not Info: a member cannot cause this. A gateway refuses an order too large for the venue to carry, so a
    // command that reaches the engine and cannot be decoded means a gateway or a sequencer is at fault, or the WAL record
    // has been damaged.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineStateMachine: {} seq={} from comp_id='{}' ClOrdID='{}' could not be decoded: {} -- refused to its member{}",
               command.kind == UnreadableCommand::Kind::new_order ? "NOS" : "OCR", sequence_number, session.comp_id_view(), command.cl_ord_id,
               command.cause == UnreadableCommand::Cause::too_many_group_entries ? "its repeating groups need more space than the engine decodes them into"
                                                                                 : "its bytes do not make a command of its kind",
               live ? "" : " -- during catch-up, reported as a possible repeat");
    ReportIdentifiers::Buffer exec_id_buffer{};
    send_unreadable_refusal(command, sequence_number, transact_time, session, repeat, exec_id_buffer);
    if (!out_of_sequence) {
        publish_after_refusal(sequence_number, source);
    }
}

void MatchingEngineStateMachine::send_unreadable_refusal(const UnreadableCommand& command, int64_t sequence_number, int64_t transact_time,
                                                         const fix_common::SessionIdentity& session, ReportIsRepeat repeat,
                                                         ReportIdentifiers::Buffer& exec_id_buffer) {
    const bool is_cancel = command.kind == UnreadableCommand::Kind::cancel;
    ReportIdentifiers::Buffer order_id_buffer{};
    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = "NONE";
    execution_report.exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
    execution_report.symbol = command.symbol;
    execution_report.side = command.side;
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = !command.cl_ord_id.empty();
    execution_report.cl_ord_id = command.cl_ord_id;
    if (is_cancel) {
        // Carried so the gateways send the report to the member as an OrderCancelReject, which must name the order.
        execution_report.has_orig_cl_ord_id = true;
        execution_report.orig_cl_ord_id = command.orig_cl_ord_id.empty() ? std::string_view{"NONE"} : command.orig_cl_ord_id;
        describe_order_named(execution_report, command.orig_cl_ord_id, session, order_id_buffer);
    }
    execution_report.has_order_qty = !command.order_qty.empty();
    execution_report.order_qty = command.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    if (command.cause == UnreadableCommand::Cause::too_many_group_entries) {
        execution_report.text = "Venue could not process the order: it has more repeating group entries than the venue can hold";
    } else {
        execution_report.text = is_cancel ? "Venue could not read the cancel. The order is unchanged" : "Venue could not read the order";
    }
    send_report(execution_report, sequence_number, session, repeat);
}

void MatchingEngineStateMachine::pass_over_unreadable_command(int64_t sequence_number, int16_t pdu_id, CommandSource source) {
    const bool live = source == CommandSource::live;
    if (!live && applied_before(sequence_number)) {
        return;
    }
    if (live && sequence_goes_backwards(sequence_number)) {
        return;
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineStateMachine: the venue's own command seq={} (pdu_id {}) could not be decoded -- passed over without being applied, so the "
               "venue software that wrote it, or the WAL record, is at fault",
               sequence_number, pdu_id);
    publish_after_refusal(sequence_number, source);
}

void MatchingEngineStateMachine::begin_command() {
    reports_for_command_ = 0;
    book_changed_by_command_ = false;
}

void MatchingEngineStateMachine::send_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t sequence_number,
                                             const fix_common::SessionIdentity& session, ReportIsRepeat repeat) {
    outputs_.send_report(report, sequence_number, sequence_number, session, repeat);
    ++reports_for_command_;
}

void MatchingEngineStateMachine::apply_new_order_unguarded(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                                           int32_t trading_date, const fix_common::SessionIdentity& session, CommandSource source) {
    // One path, whichever way the order arrives, so that an engine that applies it live and one that applies it while
    // catching up hold the same book and send the same reports. The source makes these differences and no others: a
    // catch-up does not check the order of sequence numbers, whose records are below the position by construction; its
    // reports are marked as possible repeats, because
    // nothing in the record says whether an earlier engine reported it (R-0122); and an order it puts on the book is
    // not counted as processed.
    //
    // A catch-up reports every order it applies. Most of these records were reported by the engine that served them,
    // but some were never sent to any engine, such as an order a sequencer wrote to the WAL and then died before sending
    // on, when no engine led after it: nothing ever reported it, and staying silent would leave it resting on the book
    // with its member never told it exists (BUG-0064).
    //
    // An order arriving live while no connection for reports is up is acted on all the same: it is in the sequencer's
    // WAL, and the book must agree with the WAL. Its reports are held by MatchingEngineThread until a connection is
    // established (docs/bug_list.md BUG-0120).
    const bool live = source == CommandSource::live;
    const ReportIsRepeat repeat = live ? ReportIsRepeat::no : ReportIsRepeat::yes;

    if (!live && applied_before(sequence_number)) {
        return;
    }
    if (!ReportIdentifiers::fits(sequence_number, 0)) {
        refuse_to_name(sequence_number);
        return;
    }
    identifiers_.use_trading_date(trading_date);
    if (live && sequence_goes_backwards(sequence_number)) {
        // Not published: the sequence number is at or below the position already published.
        refuse_out_of_sequence_order(view, sequence_number, transact_time, session);
        return;
    }
    if (transact_time == 0 || trading_date == 0) {
        refuse_order_without_time(view, sequence_number, transact_time, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }
    // A later command in the WAL voided this one. Every engine is told of a void before it reaches the commands it names,
    // so every engine answers this one alike, and none applies it (docs/availability/voided_commands.md, section 3.2).
    if (const fix_common::VoidedRange* voided = voids_.voiding(sequence_number, fix_common::VoidedKind::new_order); voided != nullptr) {
        refuse_voided_order(view, sequence_number, transact_time, session, *voided, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }
    if (const OverLongField over_long = over_long_field(view); over_long.name != nullptr) {
        refuse_over_long_order(view, over_long, sequence_number, transact_time, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }
    const OrderKey order_key = OrderKey::make(session, view.cl_ord_id);

    // Stack-allocated ID buffers -- no heap allocation.
    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);

    // Refuse everything while trading is halted, and say so in the reply to the order the
    // member sent. That is how a member learns of a halt: it is the answer to the question it
    // actually asked, and it reaches the member who is trading, which is the member who needs
    // to know. A broadcast should exist as well and does not replace this -- see
    // docs/availability/design_notes.md section 15.
    //
    // During a catch-up too: the halt was set by a command at a position in the WAL, so the engine that applied this
    // order live refused it, and an engine catching up must refuse it as well to hold the same book.
    if (book_.halted()) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                   "MatchingEngineStateMachine: trading is halted -- refusing NOS ClOrdID={} (session comp_id='{}')", view.cl_ord_id, session.comp_id_view());

        pubsub_itc_fw_app::ExecutionReport halt_rejection{};
        halt_rejection.order_id = "NONE";
        halt_rejection.exec_id = exec_id;
        halt_rejection.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
        halt_rejection.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
        halt_rejection.symbol = view.symbol;
        halt_rejection.side = view.side;
        halt_rejection.leaves_qty = "0";
        halt_rejection.cum_qty = "0";
        halt_rejection.avg_px = "0.00";
        halt_rejection.transact_time = transact_time;
        halt_rejection.has_cl_ord_id = true;
        halt_rejection.cl_ord_id = view.cl_ord_id;
        halt_rejection.has_order_qty = true;
        halt_rejection.order_qty = view.order_qty;
        halt_rejection.has_ord_rej_reason = true;
        // The venue is closed to business rather than the order being wrong, which is what
        // this reason says and none of the others do.
        halt_rejection.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::ExchangeClosed;
        halt_rejection.has_text = true;
        halt_rejection.text = "trading is halted";

        send_report(halt_rejection, sequence_number, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }

    // Reject duplicate ClOrdID within the same FIX session, whichever way the order arrives: the
    // record in the WAL is a second order with an identifier the session already has open.
    //
    // Info rather than Warning: the member is doing what R-0003 tells it to. A member that
    // does not know whether the venue took an order resubmits under the original identifier,
    // and R-0006 requires the venue to refuse it. Both sides are behaving as specified, so
    // this is not a fault of the venue's and must not be logged as one.
    if (book_.contains(order_key)) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineStateMachine: duplicate ClOrdID={} (session comp_id='{}') -- rejecting NOS{}",
                   view.cl_ord_id, session.comp_id_view(), live ? "" : " -- during catch-up, reported as a possible repeat");
        outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::RefusedDuplicate, repeat, sequence_number, {});

        pubsub_itc_fw_app::ExecutionReport execution_report{};
        execution_report.order_id = "NONE";
        execution_report.exec_id = exec_id;
        execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
        execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
        execution_report.symbol = view.symbol;
        execution_report.side = view.side;
        execution_report.leaves_qty = "0";
        execution_report.cum_qty = "0";
        execution_report.avg_px = "0.00";
        execution_report.transact_time = transact_time;
        execution_report.has_cl_ord_id = true;
        execution_report.cl_ord_id = view.cl_ord_id;
        execution_report.has_order_qty = true;
        execution_report.order_qty = view.order_qty;
        execution_report.has_ord_rej_reason = true;
        execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::DuplicateOrder;

        send_report(execution_report, sequence_number, session, repeat);
        publish_after_refusal(sequence_number, source);
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineStateMachine: sent rejection ER ExecID={} ClOrdID={} (DuplicateOrder)", exec_id,
                   view.cl_ord_id);
        return;
    }

    // Accept the order: add to book and acknowledge with ExecType=New.
    ReportIdentifiers::Buffer order_id_buffer{};
    const std::string_view order_id = identifiers_.order_id(order_id_buffer, sequence_number);

    OrderEntry entry{};
    entry.placed_at_seq_no = sequence_number;
    entry.session = session;
    entry.side = view.side;
    entry.has_price = view.has_price;
    entry.ord_type = view.ord_type;
    entry.has_time_in_force = view.has_time_in_force;
    entry.time_in_force = view.time_in_force;
    // Stored exactly as sent -- no rounding to a session close, no trading-calendar
    // resolution, no clamp to a maximum lifetime. See OrderEntry::expire_time for why this
    // is a decision rather than merely the absence of one.
    entry.has_expire_time = view.has_expire_time;
    entry.expire_time = view.expire_time;
    entry.set_symbol(view.symbol);
    entry.set_order_qty(view.order_qty);
    if (view.has_price) {
        entry.set_price(view.price);
    }
    const bool added = book_.add(order_key, entry, sequence_number);
    book_changed_by_command_ = added;
    if (!added) {
        // The region is full, so the venue cannot record this order in a form that would
        // survive a restart, and must not accept what it cannot account for afterwards. A
        // refusal is the only one of the three answers a member can act on: growing the region
        // would fault pages in on this thread, and reusing the oldest record would silently
        // lose an order the venue had accepted. See docs/durability/open_order_checkpoint.md.
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: order book region full at {} order(s) -- rejecting NOS seq={} ClOrdID={} (session comp_id='{}'){}",
                   book_.region_capacity(), sequence_number, view.cl_ord_id, session.comp_id_view(),
                   live ? "" : " -- during catch-up, reported as a possible repeat");
        if (live) {
            outputs_.order_refused_for_a_full_book();
        }

        pubsub_itc_fw_app::ExecutionReport book_full_rejection{};
        book_full_rejection.order_id = "NONE";
        book_full_rejection.exec_id = exec_id;
        book_full_rejection.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
        book_full_rejection.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
        book_full_rejection.symbol = view.symbol;
        book_full_rejection.side = view.side;
        book_full_rejection.leaves_qty = "0";
        book_full_rejection.cum_qty = "0";
        book_full_rejection.avg_px = "0.00";
        book_full_rejection.transact_time = transact_time;
        book_full_rejection.has_cl_ord_id = true;
        book_full_rejection.cl_ord_id = view.cl_ord_id;
        book_full_rejection.has_order_qty = true;
        book_full_rejection.order_qty = view.order_qty;
        book_full_rejection.has_ord_rej_reason = true;
        // None of the specific reasons fits: nothing is wrong with the order or the member.
        // The text says what is, because the reason code alone would leave the member looking
        // for a fault of its own that it will not find.
        book_full_rejection.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
        book_full_rejection.has_text = true;
        book_full_rejection.text = "the venue is holding as many open orders as it can";

        send_report(book_full_rejection, sequence_number, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }

    if (live) {
        // Counted on the one path that puts a live order on the book. An order applied from a catch-up was counted, if
        // at all, by the engine that served it, and a refusal is not an order processed.
        outputs_.order_accepted();
    }

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = order_id;
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::New;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::New;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.leaves_qty = view.order_qty;
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    // The time the venue took the order, not the time it got round to saying so. A member
    // reconciling its day wants when the order was accepted.
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    execution_report.has_order_qty = true;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_type = true;
    execution_report.ord_type = view.ord_type;
    // Echoed so the gateway can tell a persistent order from a day order without holding
    // the original NOS. Cancel-on-disconnect exempts GoodTillCancel and GoodTillDate, and
    // the ER is the only thing the gateway sees for an order resting on the book.
    if (view.has_expire_time) {
        // The member's confirmation of when its order dies -- one of the terms it is
        // trading on, and the only way it can tell which expiry convention this venue
        // follows. (The FIX rendering on the wire is second-precision, matching what the
        // gateway's inbound parser reads; that is a property of the protocol hop rather
        // than an adjustment to the value.)
        execution_report.has_expire_time = true;
        execution_report.expire_time = view.expire_time;
    }
    if (view.has_time_in_force) {
        execution_report.has_time_in_force = true;
        execution_report.time_in_force = view.time_in_force;
    }
    if (view.has_price) {
        execution_report.has_price = true;
        execution_report.price = view.price;
    }

    copy_terms_not_used_here(view, execution_report);

    // Echo the order's NoUnderlyings and NoPartyIDs groups back on the acknowledgement so
    // downstream topic subscribers see the instrument legs and parties the client sent. The
    // element arrays live in the reusable execution_report_group_arena_buffer_ (string_views point into
    // the still-live NOS payload); the report is encoded synchronously by send_report below.
    // The arena is sized to need, not a fixed cap: echo, and if it was too small (bytes_used
    // exceeds it) grow to the requirement and retry, so large group sets are never silently
    // dropped. bytes_used reports the true need even when an allocation was refused.
    for (;;) {
        pubsub_itc_fw::BumpAllocator group_arena(execution_report_group_arena_buffer_.data(), execution_report_group_arena_buffer_.size());
        execution_report.no_underlyings = {};
        execution_report.no_party_i_ds = {};
        echo_underlyings(view.no_underlyings, group_arena, execution_report.no_underlyings);
        echo_parties(view.no_party_i_ds, group_arena, execution_report.no_party_i_ds);
        if (group_arena.bytes_used() <= execution_report_group_arena_buffer_.size() ||
            execution_report_group_arena_buffer_.size() >= max_execution_report_group_arena_size) {
            break;
        }
        execution_report_group_arena_buffer_.resize(std::max(group_arena.bytes_used(), execution_report_group_arena_buffer_.size() * 2));
    }

    // The session comes from the record rather than from the sequencer's routing map: an order that was never
    // forwarded was never entered in that map, so the identity on the envelope is the only way a catch-up's report
    // reaches the member who placed it.
    send_report(execution_report, sequence_number, session, repeat);
    // Last, and only now. The report has left, so a death from here loses nothing: the
    // record is already in the region and this says how far the region can be trusted.
    book_.publish(sequence_number);

    // At Debug, because it is written for every order: at Info it costs 226 bytes per order, about
    // 9.5 GB a day at 40 million orders. Nothing reads it. A test learns that an order was accepted
    // from the OrderOutcome test event below, and a load run from the counter orders_processed_total.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug, "MatchingEngineStateMachine: accepted NOS seq={} OrderID={} ExecID={} ClOrdID={} book_size={}{}",
               sequence_number, order_id, exec_id, view.cl_ord_id, book_.size(), live ? "" : " -- during catch-up, reported as a possible repeat");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::Accepted, repeat, sequence_number, {});
}

void MatchingEngineStateMachine::apply_cancel_unguarded(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                                        int32_t trading_date, const fix_common::SessionIdentity& session, CommandSource source) {
    // One path, whichever way the cancel arrives, for the reasons apply_new_order gives, with the same differences. A
    // cancel may have been sent to no engine either, so its member is still holding an order it believes is live, and a
    // catch-up reports it. Acted on even with no connection for reports up, as an order is.
    const bool live = source == CommandSource::live;
    const ReportIsRepeat repeat = live ? ReportIsRepeat::no : ReportIsRepeat::yes;

    if (!live && applied_before(sequence_number)) {
        return;
    }
    if (!ReportIdentifiers::fits(sequence_number, 0)) {
        refuse_to_name(sequence_number);
        return;
    }
    identifiers_.use_trading_date(trading_date);
    if (live && sequence_goes_backwards(sequence_number)) {
        // Not published, as for an order.
        refuse_out_of_sequence_cancel(view, sequence_number, transact_time, session);
        return;
    }
    if (transact_time == 0 || trading_date == 0) {
        refuse_cancel_without_time(view, sequence_number, transact_time, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }
    // As for a new order. A void of new orders only leaves a cancel to be applied: applied late, it still does what its
    // member asked.
    if (const fix_common::VoidedRange* voided = voids_.voiding(sequence_number, fix_common::VoidedKind::cancel); voided != nullptr) {
        refuse_voided_cancel(view, sequence_number, transact_time, session, *voided, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }
    if (!OrderKey::fits(view.cl_ord_id) || !OrderKey::fits(view.orig_cl_ord_id)) {
        refuse_over_long_cancel(view, sequence_number, transact_time, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }
    const OrderKey orig_key = OrderKey::make(session, view.orig_cl_ord_id);

    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);

    // At Debug, because it is written for every cancel, as the line for each accepted order is.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug, "MatchingEngineStateMachine: OrderCancelRequest seq={} ClOrdID={} OrigClOrdID={} Symbol={} Side={}{}",
               sequence_number, view.cl_ord_id, view.orig_cl_ord_id, view.symbol, static_cast<char>(view.side), live ? "" : " -- during catch-up");

    const OrderEntry* found = book_.find(orig_key);
    if (found == nullptr) {
        pubsub_itc_fw_app::ExecutionReport execution_report{};
        execution_report.order_id = "NONE";
        execution_report.exec_id = exec_id;
        execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
        execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
        execution_report.symbol = view.symbol;
        execution_report.side = view.side;
        execution_report.leaves_qty = "0";
        execution_report.cum_qty = "0";
        execution_report.avg_px = "0.00";
        execution_report.transact_time = transact_time;
        execution_report.has_cl_ord_id = true;
        execution_report.cl_ord_id = view.cl_ord_id;
        execution_report.has_orig_cl_ord_id = true;
        execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
        execution_report.has_order_qty = view.has_order_qty;
        execution_report.order_qty = view.order_qty;
        execution_report.has_ord_rej_reason = true;
        execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::UnknownOrder;

        send_report(execution_report, sequence_number, session, repeat);
        publish_after_refusal(sequence_number, source);
        // Info: a member asking to cancel an order the venue does not hold is the member's doing,
        // and the venue has answered it correctly.
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "MatchingEngineStateMachine: sent rejection ER ExecID={} OrigClOrdID={} (UnknownOrder){}", exec_id,
                   view.orig_cl_ord_id, live ? "" : " -- during catch-up, reported as a possible repeat");
        outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedUnknown, repeat, sequence_number,
                               view.orig_cl_ord_id);
        return;
    }

    if (view.symbol != found->get_symbol() || view.side != found->side) {
        refuse_mismatched_cancel(view, *found, sequence_number, transact_time, session, repeat);
        publish_after_refusal(sequence_number, source);
        return;
    }

    // Order found -- cancel it. Copied out first, because removing it releases the record it
    // was read from and the report below is built from these terms.
    const OrderEntry entry = *found;
    book_.remove(orig_key);
    book_changed_by_command_ = true;

    ReportIdentifiers::Buffer order_id_buffer{};
    const std::string_view order_id = identifiers_.order_id(order_id_buffer, entry.placed_at_seq_no);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = order_id;
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Canceled;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Canceled;
    execution_report.symbol = entry.get_symbol();
    execution_report.side = entry.side;
    // A report describes the order it concerns, and a cancel is no exception: a member
    // reconciling a cancel it did not initiate -- one arriving on a reconnect, say -- has
    // only the report to tell it which order this was.
    if (entry.has_time_in_force) {
        execution_report.has_time_in_force = true;
        execution_report.time_in_force = entry.time_in_force;
    }
    if (entry.has_expire_time) {
        execution_report.has_expire_time = true;
        execution_report.expire_time = entry.expire_time;
    }
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    execution_report.has_orig_cl_ord_id = true;
    execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
    execution_report.has_order_qty = true;
    execution_report.order_qty = entry.get_order_qty();
    if (entry.has_price) {
        execution_report.has_price = true;
        execution_report.price = entry.get_price();
    }
    execution_report.has_ord_type = true;
    execution_report.ord_type = entry.ord_type;

    send_report(execution_report, sequence_number, session, repeat);

    // Last, and only now, for the same reason as on the accept path.
    book_.publish(sequence_number);

    // At Debug, because it is written for every cancel. A test learns that a cancel was done from the
    // OrderOutcome test event below.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug,
               "MatchingEngineStateMachine: sent cancel ER OrderID={} ExecID={} ClOrdID={} OrigClOrdID={} book_size={}{}", order_id, exec_id, view.cl_ord_id,
               view.orig_cl_ord_id, book_.size(), live ? "" : " -- during catch-up, reported as a possible repeat");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::Cancelled, repeat, sequence_number, view.orig_cl_ord_id);
}

MatchingEngineStateMachine::OverLongField MatchingEngineStateMachine::over_long_field(const pubsub_itc_fw_app::NewOrderSingleView& view) {
    if (!OrderKey::fits(view.cl_ord_id)) {
        return {"ClOrdID", view.cl_ord_id.size(), fix_order_limits::max_cl_ord_id_length};
    }
    if (view.symbol.size() > max_symbol_length) {
        return {"Symbol", view.symbol.size(), max_symbol_length};
    }
    if (view.order_qty.size() > max_qty_length) {
        return {"OrderQty", view.order_qty.size(), max_qty_length};
    }
    if (view.has_price && view.price.size() > max_price_length) {
        return {"Price", view.price.size(), max_price_length};
    }
    return {};
}

void MatchingEngineStateMachine::refuse_over_long_order(const pubsub_itc_fw_app::NewOrderSingleView& view, const OverLongField& over_long,
                                                        int64_t sequence_number, int64_t transact_time, const fix_common::SessionIdentity& session,
                                                        ReportIsRepeat repeat) {
    // Refused rather than cut short: each field of the book's entry holds a fixed number of characters. A ClOrdID cut
    // short could make two orders one; any other field cut short would be reported back to the member as something it
    // did not send. Info: the gateways refuse these first, so one reaching here is unusual, but it is the member's.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineStateMachine: refusing NOS seq={} -- {} is {} characters, longer than the {} the book holds (session comp_id='{}'){}",
               sequence_number, over_long.name, over_long.length, over_long.limit, session.comp_id_view(),
               repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::RefusedTooLong, repeat, sequence_number, {});

    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
    std::array<char, 64> text_buffer{};
    const auto text_written = fmt::format_to_n(text_buffer.data(), text_buffer.size(), "{} exceeds maximum length of {}", over_long.name, over_long.limit);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = "NONE";
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    execution_report.has_order_qty = true;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = std::string_view(text_buffer.data(), std::min(static_cast<size_t>(text_written.size), text_buffer.size()));
    send_report(execution_report, sequence_number, session, repeat);
}

void MatchingEngineStateMachine::refuse_over_long_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                                         const fix_common::SessionIdentity& session, ReportIsRepeat repeat) {
    const bool orig_too_long = !OrderKey::fits(view.orig_cl_ord_id);
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineStateMachine: refusing OCR seq={} -- {} is {} characters, longer than the {} the book holds (session comp_id='{}'){}",
               sequence_number, orig_too_long ? "OrigClOrdID" : "ClOrdID", orig_too_long ? view.orig_cl_ord_id.size() : view.cl_ord_id.size(),
               fix_order_limits::max_cl_ord_id_length, session.comp_id_view(),
               repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedTooLong, repeat, sequence_number, view.orig_cl_ord_id);

    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
    std::array<char, 64> text_buffer{};
    const auto text_written = fmt::format_to_n(text_buffer.data(), text_buffer.size(), "{} exceeds maximum length of {}",
                                               orig_too_long ? "OrigClOrdID" : "ClOrdID", fix_order_limits::max_cl_ord_id_length);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    ReportIdentifiers::Buffer order_id_buffer{};
    describe_order_named(execution_report, view.orig_cl_ord_id, session, order_id_buffer);
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    // Carried so the gateways recognise the report as a refused cancel, and send it to the member
    // as an OrderCancelReject rather than as a rejected order.
    execution_report.has_orig_cl_ord_id = true;
    execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
    execution_report.has_order_qty = view.has_order_qty;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = std::string_view(text_buffer.data(), std::min(static_cast<size_t>(text_written.size), text_buffer.size()));
    send_report(execution_report, sequence_number, session, repeat);
}

namespace {

// The reason a member is given for a command that was voided, which is all it can be told of why.
std::string_view voided_order_text(pubsub_itc_fw_app::VoidReason reason) {
    return reason == pubsub_itc_fw_app::VoidReason::HeldWhenTradingHalted ? "Trading halted while the order was waiting to be matched"
                                                                          : "Venue could not process the order: the matching engines stopped while applying it";
}

std::string_view voided_cancel_text(pubsub_itc_fw_app::VoidReason reason) {
    return reason == pubsub_itc_fw_app::VoidReason::HeldWhenTradingHalted
               ? "Trading halted while the cancel was waiting to be applied. The order is unchanged"
               : "Venue could not process the cancel: the matching engines stopped while applying it. The order is unchanged";
}

} // namespaces

void MatchingEngineStateMachine::refuse_voided_order(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                                     const fix_common::SessionIdentity& session, const fix_common::VoidedRange& voided, ReportIsRepeat repeat) {
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
               "MatchingEngineStateMachine: refusing NOS seq={} ClOrdID={} (session comp_id='{}') -- voided by the command at seq={} ({}){}", sequence_number,
               view.cl_ord_id, session.comp_id_view(), voided.void_seq_no, pubsub_itc_fw_app::to_string(voided.reason),
               repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::RefusedVoided, repeat, sequence_number, {});

    ReportIdentifiers::Buffer exec_id_buffer{};
    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = "NONE";
    execution_report.exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    execution_report.has_order_qty = true;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    // Closed to business when trading halted while the order waited, as for an order refused while halted; otherwise
    // nothing is wrong with the order or the member, and the text says what is.
    execution_report.ord_rej_reason = voided.reason == pubsub_itc_fw_app::VoidReason::HeldWhenTradingHalted ? pubsub_itc_fw_app::OrdRejReason::ExchangeClosed
                                                                                                            : pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = voided_order_text(voided.reason);
    send_report(execution_report, sequence_number, session, repeat);
}

void MatchingEngineStateMachine::refuse_voided_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number, int64_t transact_time,
                                                      const fix_common::SessionIdentity& session, const fix_common::VoidedRange& voided,
                                                      ReportIsRepeat repeat) {
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
               "MatchingEngineStateMachine: refusing OCR seq={} OrigClOrdID={} (session comp_id='{}') -- voided by the command at seq={} ({}){}",
               sequence_number, view.orig_cl_ord_id, session.comp_id_view(), voided.void_seq_no, pubsub_itc_fw_app::to_string(voided.reason),
               repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedVoided, repeat, sequence_number, view.orig_cl_ord_id);

    ReportIdentifiers::Buffer exec_id_buffer{};
    pubsub_itc_fw_app::ExecutionReport execution_report{};
    ReportIdentifiers::Buffer order_id_buffer{};
    describe_order_named(execution_report, view.orig_cl_ord_id, session, order_id_buffer);
    execution_report.exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    // Carried so the gateways send the report to the member as an OrderCancelReject.
    execution_report.has_orig_cl_ord_id = true;
    execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
    execution_report.has_order_qty = view.has_order_qty;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = execution_report.ord_status == pubsub_itc_fw_app::OrdStatus::New ? pubsub_itc_fw_app::OrdRejReason::Other
                                                                                                       : pubsub_itc_fw_app::OrdRejReason::UnknownOrder;
    execution_report.has_text = true;
    execution_report.text = voided_cancel_text(voided.reason);
    send_report(execution_report, sequence_number, session, repeat);
}

void MatchingEngineStateMachine::describe_order_named(pubsub_itc_fw_app::ExecutionReport& report, std::string_view orig_cl_ord_id,
                                                      const fix_common::SessionIdentity& session, ReportIdentifiers::Buffer& order_id_buffer) {
    const OrderEntry* found = OrderKey::fits(orig_cl_ord_id) ? book_.find(OrderKey::make(session, orig_cl_ord_id)) : nullptr;
    report.order_id = found != nullptr ? identifiers_.order_id(order_id_buffer, found->placed_at_seq_no) : std::string_view("NONE");
    report.ord_status = found != nullptr ? pubsub_itc_fw_app::OrdStatus::New : pubsub_itc_fw_app::OrdStatus::Rejected;
    report.leaves_qty = found != nullptr ? found->get_order_qty() : std::string_view("0");
}

void MatchingEngineStateMachine::refuse_mismatched_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, const OrderEntry& entry,
                                                          int64_t sequence_number, int64_t transact_time, const fix_common::SessionIdentity& session,
                                                          ReportIsRepeat repeat) {
    const bool symbol_differs = view.symbol != entry.get_symbol();
    const bool side_differs = view.side != entry.side;
    std::string_view text = "Side differs from the order's. The order is unchanged";
    if (symbol_differs && side_differs) {
        text = "Symbol and Side differ from the order's. The order is unchanged";
    } else if (symbol_differs) {
        text = "Symbol differs from the order's. The order is unchanged";
    }
    // Info: the member's mistake, which the venue answers.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineStateMachine: refusing OCR seq={} OrigClOrdID={} (session comp_id='{}') -- it names Symbol={} Side={} and the order has "
               "Symbol={} Side={}{}",
               sequence_number, view.orig_cl_ord_id, session.comp_id_view(), view.symbol, static_cast<char>(view.side), entry.get_symbol(),
               static_cast<char>(entry.side), repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    outputs_.order_outcome(session, view.cl_ord_id, pubsub_itc_fw_app::OrderOutcomeKind::CancelRefusedMismatch, repeat, sequence_number, view.orig_cl_ord_id);

    ReportIdentifiers::Buffer exec_id_buffer{};
    pubsub_itc_fw_app::ExecutionReport execution_report{};
    ReportIdentifiers::Buffer order_id_buffer{};
    describe_order_named(execution_report, view.orig_cl_ord_id, session, order_id_buffer);
    execution_report.exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    // Carried so the gateways send the report to the member as an OrderCancelReject.
    execution_report.has_orig_cl_ord_id = true;
    execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
    execution_report.has_order_qty = view.has_order_qty;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = text;
    send_report(execution_report, sequence_number, session, repeat);
}

MatchingEngineStateMachine::VoidLearned MatchingEngineStateMachine::learn_void(const fix_common::VoidedRange& voided) {
    if (!voids_.add(voided)) {
        return VoidLearned::already_known;
    }
    // A void at or below the position the region records was told to an earlier process with this region, which acted on
    // it before reaching the commands it names: one that learned of it too late marked the region unusable, and no engine
    // starts from a region marked so.
    if (voided.void_seq_no <= book_.voids_known_through()) {
        return VoidLearned::already_known;
    }
    book_.set_voids_known_through(voided.void_seq_no);
    if (voided.first_seq_no <= highest_applied_seq_no_) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: told of the void at seq={} of the commands from seq={} to seq={} ({}) after applying commands up to seq={} "
                   "-- any of them it applied cannot be undone, so this engine's book may differ from the one every engine told in time holds",
                   voided.void_seq_no, voided.first_seq_no, voided.last_seq_no, pubsub_itc_fw_app::to_string(voided.reason), highest_applied_seq_no_);
        return VoidLearned::after_applying_some;
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
               "MatchingEngineStateMachine: told of the void at seq={} of the {}commands from seq={} to seq={} ({}) -- each is answered with a rejection "
               "instead of being applied",
               voided.void_seq_no, voided.new_orders_only ? "new orders among the " : "", voided.first_seq_no, voided.last_seq_no,
               pubsub_itc_fw_app::to_string(voided.reason));
    return VoidLearned::before_its_commands;
}

MatchingEngineStateMachine::VoidCommandsApplied MatchingEngineStateMachine::apply_void_commands(const pubsub_itc_fw_app::VoidCommandsView& view,
                                                                                                int64_t sequence_number, CommandSource source) {
    refuse_while_a_cancel_is_under_way("VoidCommands", sequence_number);
    VoidCommandsApplied result;
    const bool live = source == CommandSource::live;
    if (!live && applied_before(sequence_number)) {
        return result;
    }
    if (live && sequence_goes_backwards(sequence_number)) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: VoidCommands seq={} is at or below the highest command acted on -- not applied, because the WAL this "
                   "engine acted on and the one now sending disagree",
                   sequence_number);
        return result;
    }
    result.applied = true;
    // Known already when it was told of it in time, as every engine is. One not told before reaching the commands has
    // applied them: learn_void finds that, because the commands it names all come before this record.
    if (voids_.at(sequence_number) == nullptr) {
        const VoidLearned learned =
            learn_void(fix_common::VoidedRange{sequence_number, view.first_seq_no, view.last_seq_no, view.new_orders_only, view.reason});
        result.learned_too_late = learned == VoidLearned::after_applying_some;
    }
    book_.publish(sequence_number);
    return result;
}

bool MatchingEngineStateMachine::applied_before(int64_t sequence_number) {
    // A catch-up can deliver records this engine has already applied: live, after an order was discarded while this
    // instance held no lease, or by an earlier catch-up that was cut short. Such a record is not applied twice. It
    // produces no report, because the member was answered when it was applied, and does not move the published
    // position, which is already at or above it.
    if (sequence_number > highest_applied_seq_no_) {
        highest_applied_seq_no_ = sequence_number;
        return false;
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug,
               "MatchingEngineStateMachine: catch-up record seq={} is at or below {}, the highest already applied -- not applied again", sequence_number,
               highest_applied_seq_no_);
    return true;
}

bool MatchingEngineStateMachine::sequence_goes_backwards(int64_t sequence_number) {
    if (sequence_number <= highest_applied_seq_no_) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: a command arrived with sequence number {}, not above {}, the highest this engine has already acted on -- "
                   "refusing it, because acting on it would leave the book disagreeing with the leading sequencer's WAL",
                   sequence_number, highest_applied_seq_no_);
        return true;
    }
    highest_applied_seq_no_ = sequence_number;
    return false;
}

void MatchingEngineStateMachine::refuse_out_of_sequence_order(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                                              const fix_common::SessionIdentity& session) {
    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = "NONE";
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    execution_report.has_order_qty = true;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = "Venue could not process the order: it arrived out of sequence";
    send_report(execution_report, sequence_number, session, ReportIsRepeat::no);
}

void MatchingEngineStateMachine::refuse_out_of_sequence_cancel(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number,
                                                               int64_t transact_time, const fix_common::SessionIdentity& session) {
    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    ReportIdentifiers::Buffer order_id_buffer{};
    describe_order_named(execution_report, view.orig_cl_ord_id, session, order_id_buffer);
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    // Carried so the gateways send the report to the member as an OrderCancelReject.
    execution_report.has_orig_cl_ord_id = true;
    execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
    execution_report.has_order_qty = view.has_order_qty;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = "Venue could not process the cancel: it arrived out of sequence. The order is unchanged";
    send_report(execution_report, sequence_number, session, ReportIsRepeat::no);
}

void MatchingEngineStateMachine::refuse_order_without_time(const pubsub_itc_fw_app::NewOrderSingleView& view, int64_t sequence_number, int64_t transact_time,
                                                           const fix_common::SessionIdentity& session, ReportIsRepeat repeat) {
    // The sequencer writes the time it took every command, and the trading date, into the command's WAL
    // record, so a command without either is a defect in the sequencer. The engine does not supply one of
    // its own, which would differ from engine to engine and from one replay to the next.
    const std::string_view missing = transact_time == 0 ? "time" : "trading date";
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineStateMachine: refusing NOS seq={} ClOrdID={} (session comp_id='{}') -- its WAL record carries no {}, which the sequencer "
               "always writes, so the sequencer is at fault{}",
               sequence_number, view.cl_ord_id, session.comp_id_view(), missing,
               repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = "NONE";
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    // What the command carried, zero where it carried no time: the same on every engine and every replay.
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    execution_report.has_order_qty = true;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text =
        transact_time == 0 ? "Venue could not process the order: it carried no time" : "Venue could not process the order: it carried no trading date";
    send_report(execution_report, sequence_number, session, repeat);
}

void MatchingEngineStateMachine::refuse_cancel_without_time(const pubsub_itc_fw_app::OrderCancelRequestView& view, int64_t sequence_number,
                                                            int64_t transact_time, const fix_common::SessionIdentity& session, ReportIsRepeat repeat) {
    const std::string_view missing = transact_time == 0 ? "time" : "trading date";
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineStateMachine: refusing OCR seq={} OrigClOrdID={} (session comp_id='{}') -- its WAL record carries no {}, which the "
               "sequencer always writes, so the sequencer is at fault{}",
               sequence_number, view.orig_cl_ord_id, session.comp_id_view(), missing,
               repeat == ReportIsRepeat::yes ? " -- during catch-up, reported as a possible repeat" : "");
    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, 0);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    ReportIdentifiers::Buffer order_id_buffer{};
    describe_order_named(execution_report, view.orig_cl_ord_id, session, order_id_buffer);
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Rejected;
    execution_report.symbol = view.symbol;
    execution_report.side = view.side;
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = view.cl_ord_id;
    // Carried so the gateways send the report to the member as an OrderCancelReject.
    execution_report.has_orig_cl_ord_id = true;
    execution_report.orig_cl_ord_id = view.orig_cl_ord_id;
    execution_report.has_order_qty = view.has_order_qty;
    execution_report.order_qty = view.order_qty;
    execution_report.has_ord_rej_reason = true;
    execution_report.ord_rej_reason = pubsub_itc_fw_app::OrdRejReason::Other;
    execution_report.has_text = true;
    execution_report.text = transact_time == 0 ? "Venue could not process the cancel: it carried no time. The order is unchanged"
                                               : "Venue could not process the cancel: it carried no trading date. The order is unchanged";
    send_report(execution_report, sequence_number, session, repeat);
}

void MatchingEngineStateMachine::set_halted(TradingHalted halted) {
    if ((halted == TradingHalted::yes) == book_.halted()) {
        return;
    }
    book_.set_halted(halted);
}

void MatchingEngineStateMachine::refuse_to_name(int64_t sequence_number) {
    // An identifier holds sequence numbers below 2^36, about 68,700 million, far above any day's WAL. A command beyond it
    // cannot be given a report whose identifier is not also some other report's, so it is not answered at all, and
    // trading halts so that nothing more is accepted that could not be named.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "MatchingEngineStateMachine: command seq={} is beyond the {} sequence numbers an identifier can hold -- not applied and not answered, "
               "and trading halts",
               sequence_number, ReportIdentifiers::sequence_number_limit);
    set_halted(TradingHalted::yes);
}

void MatchingEngineStateMachine::publish_after_refusal(int64_t sequence_number, CommandSource source) {
    // Live, the book is published only when a command has changed it: a refusal changes nothing, and is left above the
    // published position, so that an engine restarting applies it again and refuses it again, marked as a possible
    // repeat. During a catch-up the book is published after every command, so that the position the catch-up reached
    // is the position the region records. Where the published position stands is not part of what the engine reports.
    if (source == CommandSource::catch_up) {
        book_.publish(sequence_number);
    }
}

void MatchingEngineStateMachine::after_failure(int64_t sequence_number, CommandSource source, const char* what,
                                               const std::function<void(ReportIdentifiers::Buffer&)>& send_rejection) {
    // A failure while applying one command costs that command and not the engine: a C++ exception or a failed check of
    // the engine's own state, thrown by anything the command reached. Both engines of a pair, being deterministic, meet
    // it at the same command and answer it alike.
    //
    // The command is rejected to its member only when it had changed nothing and answered nothing: the checks run before
    // the book is changed, so a failure there leaves the book as it was. Where the book was changed, or a report was
    // sent, the command took effect as far as the book or the member is concerned, and a rejection would contradict it,
    // so it is only reported here.
    const bool untouched = !book_changed_by_command_ && reports_for_command_ == 0;
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error, "MatchingEngineStateMachine: command seq={} failed while it was applied: {} -- {}", sequence_number,
               what,
               untouched ? "it changed nothing, and is rejected to its member"
                         : "it had already changed the book or been answered, so it stands as far as it went, and nothing more is sent");
    try {
        if (untouched) {
            ReportIdentifiers::Buffer exec_id_buffer{};
            send_rejection(exec_id_buffer);
            publish_after_refusal(sequence_number, source);
        } else if (book_changed_by_command_) {
            book_.publish(sequence_number);
        }
    } catch (const std::exception& second) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: command seq={} could not be rejected either: {} -- its member is not answered", sequence_number, second.what());
    }
}

void MatchingEngineStateMachine::send_cancel_by_command(const OrderEntry& entry, int64_t sequence_number, int64_t place, int64_t transact_time,
                                                        ReportIsRepeat repeat, AnswersTheCommand answers) {
    ReportIdentifiers::Buffer exec_id_buffer{};
    const std::string_view exec_id = identifiers_.exec_id(exec_id_buffer, sequence_number, place);
    ReportIdentifiers::Buffer order_id_buffer{};
    const std::string_view order_id = identifiers_.order_id(order_id_buffer, entry.placed_at_seq_no);

    pubsub_itc_fw_app::ExecutionReport execution_report{};
    execution_report.order_id = order_id;
    execution_report.exec_id = exec_id;
    execution_report.exec_type = pubsub_itc_fw_app::ExecType::Canceled;
    execution_report.ord_status = pubsub_itc_fw_app::OrdStatus::Canceled;
    execution_report.symbol = entry.get_symbol();
    execution_report.side = entry.side;
    execution_report.leaves_qty = "0";
    execution_report.cum_qty = "0";
    execution_report.avg_px = "0.00";
    execution_report.transact_time = transact_time;
    execution_report.has_cl_ord_id = true;
    execution_report.cl_ord_id = entry.get_cl_ord_id();
    execution_report.has_order_qty = true;
    execution_report.order_qty = entry.get_order_qty();
    if (entry.has_price) {
        execution_report.has_price = true;
        execution_report.price = entry.get_price();
    }
    execution_report.has_ord_type = true;
    execution_report.ord_type = entry.ord_type;
    if (entry.has_time_in_force) {
        execution_report.has_time_in_force = true;
        execution_report.time_in_force = entry.time_in_force;
    }
    if (entry.has_expire_time) {
        execution_report.has_expire_time = true;
        execution_report.expire_time = entry.expire_time;
    }
    // The session that placed the order rides on the report's envelope, because no member placed the command, so the
    // sequencer finds no member's session under its sequence number. A report that answers the command carries the
    // command's sequence number, which the sequencer records as the command it answers; any other carries 0.
    outputs_.send_report(execution_report, sequence_number, answers == AnswersTheCommand::yes ? sequence_number : 0, entry.session, repeat);
}

MatchingEngineStateMachine::BookCancelledByCommand MatchingEngineStateMachine::apply_cancel_book(int64_t orders_placed_through, int64_t sequence_number,
                                                                                                 int64_t transact_time, int32_t trading_date,
                                                                                                 CommandSource source) {
    refuse_while_a_cancel_is_under_way("CancelBook", sequence_number);
    BookCancelledByCommand result;
    const bool live = source == CommandSource::live;
    if (!live && applied_before(sequence_number)) {
        return result;
    }
    if (!ReportIdentifiers::fits(sequence_number, 0)) {
        refuse_to_name(sequence_number);
        return result;
    }
    if (live && sequence_goes_backwards(sequence_number)) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: CancelBook seq={} is at or below the highest command acted on -- not applied, because the WAL this "
                   "engine acted on and the one now sending disagree",
                   sequence_number);
        return result;
    }
    if (transact_time == 0 || trading_date == 0) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: CancelBook seq={} carries no {} -- a defect in the sequencer; applied with what it carries, because it has "
                   "no member to refuse it to",
                   sequence_number, transact_time == 0 ? "time" : "trading date");
    }
    identifiers_.use_trading_date(trading_date);
    result.applied = true;
    result.open_orders = static_cast<int64_t>(book_.size());
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineStateMachine: CancelBook seq={} -- cancelling the orders placed at or before seq={}, of {} on the book{}", sequence_number,
               orders_placed_through, book_.size(), live ? "" : " -- during catch-up, reported as possible repeats");

    CancelUnderWay under_way;
    under_way.command = CancelFinished::Command::cancel_book;
    under_way.sequence_number = sequence_number;
    under_way.transact_time = transact_time;
    under_way.live = live;
    under_way.open_orders = result.open_orders;
    under_way.orders_placed_through = orders_placed_through;
    under_way.chosen = book_.choose_placed_through(orders_placed_through);
    const std::optional<CancelFinished> finished = start_cancel(std::move(under_way));
    if (finished.has_value()) {
        return finished->book;
    }
    result.finished = false;
    return result;
}

MatchingEngineStateMachine::SessionOrdersCancelled MatchingEngineStateMachine::apply_cancel_session_orders(const SessionCancel& cancel, int64_t sequence_number,
                                                                                                           int64_t transact_time, int32_t trading_date,
                                                                                                           CommandSource source) {
    refuse_while_a_cancel_is_under_way("CancelSessionOrders", sequence_number);
    SessionOrdersCancelled result;
    const bool live = source == CommandSource::live;
    if (!live && applied_before(sequence_number)) {
        return result;
    }
    if (!ReportIdentifiers::fits(sequence_number, 0)) {
        refuse_to_name(sequence_number);
        return result;
    }
    if (live && sequence_goes_backwards(sequence_number)) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: CancelSessionOrders seq={} is at or below the highest command acted on -- not applied, because the WAL "
                   "this engine acted on and the one now sending disagree",
                   sequence_number);
        return result;
    }
    identifiers_.use_trading_date(trading_date);
    result.applied = true;
    CancelUnderWay under_way;
    under_way.command = CancelFinished::Command::cancel_session_orders;
    under_way.sequence_number = sequence_number;
    under_way.transact_time = transact_time;
    under_way.live = live;
    under_way.session = cancel.session;
    under_way.most_orders = static_cast<size_t>(std::max<int32_t>(cancel.most_orders, 1));
    under_way.chosen = take_session_orders(cancel, sequence_number);
    const std::optional<CancelFinished> finished = start_cancel(std::move(under_way));
    if (finished.has_value()) {
        return finished->session;
    }
    result.finished = false;
    return result;
}

OrderBook::ChosenOrders MatchingEngineStateMachine::take_session_orders(const SessionCancel& cancel, int64_t sequence_number) {
    SessionOrdersLeft& left = session_orders_left_[cancel.session];
    // Chosen afresh by the first command, and by a later one whose first this process did not apply.
    if (cancel.orders_placed_through == sequence_number || left.placed_through != cancel.orders_placed_through) {
        left = SessionOrdersLeft{};
        left.placed_through = cancel.orders_placed_through;
        left.chosen = book_.choose_session_orders(cancel.session, cancel.orders_placed_through);
    }
    const auto most_orders = static_cast<size_t>(std::max<int32_t>(cancel.most_orders, 1));
    OrderBook::ChosenOrders taken;
    taken.reserve(std::min(most_orders, left.chosen.size() - left.next));
    while (left.next < left.chosen.size() && taken.size() < most_orders) {
        const OrderBook::ChosenOrders::value_type& order = left.chosen[left.next];
        ++left.next;
        if (book_.still_on_the_book(order)) {
            taken.push_back(order);
        }
    }
    left.cancelled += static_cast<int64_t>(taken.size());
    return taken;
}

MatchingEngineStateMachine::TechnicalEventApplied MatchingEngineStateMachine::apply_technical_event(const pubsub_itc_fw_app::TechnicalEventView& view,
                                                                                                    int64_t sequence_number, int64_t transact_time,
                                                                                                    int32_t trading_date, CommandSource source) {
    refuse_while_a_cancel_is_under_way("TechnicalEvent", sequence_number);
    TechnicalEventApplied result;
    const bool live = source == CommandSource::live;
    if (!live && applied_before(sequence_number)) {
        return result;
    }
    if (live && sequence_goes_backwards(sequence_number)) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: TechnicalEvent seq={} is at or below the highest command acted on -- not applied, because the WAL this "
                   "engine acted on and the one now sending disagree",
                   sequence_number);
        return result;
    }
    if (view.trading_day < trading_date) {
        // Published all the same, so that the position moves past it and a restart does not meet it again as new.
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                   "MatchingEngineStateMachine: TechnicalEvent seq={} is for trading day {}, older than the trading day {} of the record carrying it -- "
                   "refused, so that it cannot change trading on a later day",
                   sequence_number, view.trading_day, trading_date);
        book_.publish(sequence_number);
        return result;
    }
    if (view.phase == pubsub_itc_fw_app::TradingPhase::Closed && !ReportIdentifiers::fits(sequence_number, 0)) {
        refuse_to_name(sequence_number);
        return result;
    }
    result.applied = true;
    result.halt_changed = view.halted != book_.halted();
    set_halted(view.halted ? TradingHalted::yes : TradingHalted::no);
    if (view.phase == pubsub_itc_fw_app::TradingPhase::Closed) {
        // No command for a session's orders follows the close, so what was left for one is not kept.
        session_orders_left_.clear();
        // The close cancels every order still open (docs/venue/trading_day_plan.md, section 2.4). Every order on the book
        // was placed before the event, so every one is cancelled, and each report answers the event.
        identifiers_.use_trading_date(trading_date);
        CancelUnderWay under_way;
        under_way.command = CancelFinished::Command::close;
        under_way.sequence_number = sequence_number;
        under_way.transact_time = transact_time;
        under_way.live = live;
        under_way.answers = AnswersTheCommand::yes;
        under_way.open_orders = static_cast<int64_t>(book_.size());
        under_way.technical_event = result;
        under_way.phase = view.phase;
        under_way.trading_day = view.trading_day;
        under_way.halted = view.halted;
        under_way.reason = view.reason;
        under_way.chosen = book_.choose_placed_through(sequence_number);
        const std::optional<CancelFinished> finished = start_cancel(std::move(under_way));
        if (finished.has_value()) {
            return finished->technical_event;
        }
        result.finished = false;
        return result;
    }
    book_.publish(sequence_number);
    PUBSUB_LOG(logger_, view.halted ? pubsub_itc_fw::FwLogLevel::Error : pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineStateMachine: TechnicalEvent seq={} -- phase {}, trading day {}, {} ({}){}", sequence_number,
               pubsub_itc_fw_app::to_string(view.phase), view.trading_day, view.halted ? "trading is halted" : "trading is not halted",
               pubsub_itc_fw_app::to_string(view.reason), live ? "" : " -- during catch-up");
    return result;
}

void MatchingEngineStateMachine::set_orders_per_piece(size_t orders) {
    orders_per_piece_ = std::max<size_t>(orders, 1);
}

void MatchingEngineStateMachine::refuse_while_a_cancel_is_under_way(const char* command, int64_t sequence_number) const {
    if (cancel_under_way_.has_value()) {
        throw pubsub_itc_fw::PreconditionAssertion(
            fmt::format("MatchingEngineStateMachine: a {} at seq={} was to be applied while the cancel of seq={} has {} of its {} order(s) still to cancel -- "
                        "no command may be applied until it is finished",
                        command, sequence_number, cancel_under_way_->sequence_number, cancel_under_way_->chosen.size() - cancel_under_way_->next,
                        cancel_under_way_->chosen.size()),
            __FILE__, __LINE__);
    }
}

std::optional<MatchingEngineStateMachine::CancelFinished> MatchingEngineStateMachine::start_cancel(CancelUnderWay under_way) {
    cancel_piece(under_way);
    if (under_way.next == under_way.chosen.size()) {
        return finish_cancel(under_way);
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "MatchingEngineStateMachine: the command at seq={} cancels {} order(s), {} at a time -- the rest are cancelled in pieces, with the lease "
               "and the pacing of reports dealt with between them, and no other command applied until the last",
               under_way.sequence_number, under_way.chosen.size(), orders_per_piece_);
    cancel_under_way_.emplace(std::move(under_way));
    return std::nullopt;
}

std::optional<MatchingEngineStateMachine::CancelFinished> MatchingEngineStateMachine::continue_cancel() {
    if (!cancel_under_way_.has_value()) {
        throw pubsub_itc_fw::PreconditionAssertion("MatchingEngineStateMachine::continue_cancel: no cancel is under way", __FILE__, __LINE__);
    }
    cancel_piece(*cancel_under_way_);
    if (cancel_under_way_->next < cancel_under_way_->chosen.size()) {
        return std::nullopt;
    }
    const CancelFinished finished = finish_cancel(*cancel_under_way_);
    cancel_under_way_.reset();
    return finished;
}

void MatchingEngineStateMachine::cancel_piece(CancelUnderWay& under_way) {
    const ReportIsRepeat repeat = under_way.live ? ReportIsRepeat::no : ReportIsRepeat::yes;
    // The report's place among the command's reports is the order's place in the list chosen, so the ExecIDs are those
    // one call would give, however the orders are divided into pieces.
    auto place = static_cast<int64_t>(under_way.next);
    under_way.next += book_.remove_chosen(under_way.chosen, under_way.next, orders_per_piece_, [&](const OrderEntry& entry) {
        send_cancel_by_command(entry, under_way.sequence_number, place++, under_way.transact_time, repeat, under_way.answers);
        if (under_way.command == CancelFinished::Command::cancel_session_orders) {
            // Named by the order's own ClOrdID: the cancel is the venue's, and the member sent no ClOrdID for it.
            outputs_.order_outcome(under_way.session, entry.get_cl_ord_id(), pubsub_itc_fw_app::OrderOutcomeKind::Cancelled, repeat, under_way.sequence_number,
                                   entry.get_cl_ord_id());
        }
    });
}

MatchingEngineStateMachine::CancelFinished MatchingEngineStateMachine::finish_cancel(const CancelUnderWay& under_way) {
    CancelFinished finished;
    finished.command = under_way.command;
    finished.sequence_number = under_way.sequence_number;
    const auto cancelled = static_cast<int64_t>(under_way.chosen.size());
    const char* during_catch_up = under_way.live ? "" : " -- during catch-up, reported as possible repeats";
    switch (under_way.command) {
        case CancelFinished::Command::cancel_book:
            finished.book.applied = true;
            finished.book.open_orders = under_way.open_orders;
            finished.book.reports_sent = cancelled;
            finished.book.orders_kept = static_cast<int64_t>(book_.size());
            book_.publish(under_way.sequence_number);
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                       "MatchingEngineStateMachine: CancelBook seq={} -- {} order(s) cancelled and reported, {} placed after seq={} kept",
                       under_way.sequence_number, cancelled, finished.book.orders_kept, under_way.orders_placed_through);
            break;
        case CancelFinished::Command::cancel_session_orders:
            finished.session_cancelled = under_way.session;
            finished.session.applied = true;
            finished.session.orders_cancelled = cancelled;
            finished.session.none_left = under_way.chosen.size() < under_way.most_orders;
            if (const auto left = session_orders_left_.find(under_way.session); left != session_orders_left_.end()) {
                finished.session.cancelled_in_all = left->second.cancelled;
                if (finished.session.none_left) {
                    session_orders_left_.erase(left);
                }
            }
            book_.publish(under_way.sequence_number);
            if (finished.session.none_left) {
                PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                           "MatchingEngineStateMachine: CancelSessionOrders seq={} -- session comp_id='{}' protocol={} did not return within its grace "
                           "period: {} order(s) cancelled and reported, {} of them by this command, its GoodTillCancel and GoodTillDate orders left{}",
                           under_way.sequence_number, under_way.session.comp_id_view(), under_way.session.protocol, finished.session.cancelled_in_all,
                           cancelled, during_catch_up);
            } else {
                PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Debug,
                           "MatchingEngineStateMachine: CancelSessionOrders seq={} -- {} order(s) of session comp_id='{}' protocol={} cancelled and "
                           "reported, as many as one command cancels; the next command cancels more{}",
                           under_way.sequence_number, cancelled, under_way.session.comp_id_view(), under_way.session.protocol, during_catch_up);
            }
            break;
        case CancelFinished::Command::close:
            finished.technical_event = under_way.technical_event;
            finished.technical_event.orders_cancelled = cancelled;
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                       "MatchingEngineStateMachine: TechnicalEvent seq={} is in the closed phase -- {} of {} open order(s) cancelled and reported, each "
                       "answering seq={}{}",
                       under_way.sequence_number, cancelled, under_way.open_orders, under_way.sequence_number, during_catch_up);
            book_.publish(under_way.sequence_number);
            PUBSUB_LOG(logger_, under_way.halted ? pubsub_itc_fw::FwLogLevel::Error : pubsub_itc_fw::FwLogLevel::Info,
                       "MatchingEngineStateMachine: TechnicalEvent seq={} -- phase {}, trading day {}, {} ({}){}", under_way.sequence_number,
                       pubsub_itc_fw_app::to_string(under_way.phase), under_way.trading_day, under_way.halted ? "trading is halted" : "trading is not halted",
                       pubsub_itc_fw_app::to_string(under_way.reason), under_way.live ? "" : " -- during catch-up");
            break;
    }
    return finished;
}

} // namespaces
