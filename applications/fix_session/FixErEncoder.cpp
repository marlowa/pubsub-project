// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <ctime>
#include <string_view>

#include <FixErEncoder.hpp>

#include <fix_codec/FixMessageWriter.hpp>
#include <fix_codec/fix_dictionary.hpp>
#include <fix_orders.hpp>
#include <pubsub_itc_fw/WallClock.hpp>

#include <CancelRejection.hpp>

#include "FixMessage.hpp" // IWYU pragma: keep

namespace fix_session {
namespace {

constexpr size_t timestamp_length = 17; // YYYYMMDD-HH:MM:SS

// Formats one wall-clock instant. Split from fill_utc_timestamp so a *stored* time can be
// rendered too: a resent report has to say when the event originally happened, which is not
// the same as when this copy is going out, and only the caller knows which is which.
void fill_utc_timestamp_from(char* out, int64_t wall_time_ns) {
    const auto t = static_cast<std::time_t>(wall_time_ns / 1'000'000'000LL);
    struct tm utc {};
    gmtime_r(&t, &utc);

    // Manual digit formatting -- no strftime, no printf machinery, no locale.
    // Format: YYYYMMDD-HH:MM:SS (exactly timestamp_length = 17 bytes).
    const int year = utc.tm_year + 1900;
    const int month = utc.tm_mon + 1;
    const int day = utc.tm_mday;
    const int hour = utc.tm_hour;
    const int min = utc.tm_min;
    const int sec = utc.tm_sec;

    out[0] = static_cast<char>('0' + year / 1000);
    out[1] = static_cast<char>('0' + (year / 100) % 10);
    out[2] = static_cast<char>('0' + (year / 10) % 10);
    out[3] = static_cast<char>('0' + year % 10);
    out[4] = static_cast<char>('0' + month / 10);
    out[5] = static_cast<char>('0' + month % 10);
    out[6] = static_cast<char>('0' + day / 10);
    out[7] = static_cast<char>('0' + day % 10);
    out[8] = '-';
    out[9] = static_cast<char>('0' + hour / 10);
    out[10] = static_cast<char>('0' + hour % 10);
    out[11] = ':';
    out[12] = static_cast<char>('0' + min / 10);
    out[13] = static_cast<char>('0' + min % 10);
    out[14] = ':';
    out[15] = static_cast<char>('0' + sec / 10);
    out[16] = static_cast<char>('0' + sec % 10);
    // No NUL terminator -- callers use timestamp_length directly.
}

constexpr size_t timestamp_with_milliseconds_length = timestamp_length + 4; // YYYYMMDD-HH:MM:SS.sss

// As fill_utc_timestamp_from, with the milliseconds, the finest fraction FIX 5.0 SP2 allows.
void fill_utc_timestamp_with_milliseconds_from(char* out, int64_t wall_time_ns) {
    fill_utc_timestamp_from(out, wall_time_ns);
    const auto milliseconds = static_cast<int>((wall_time_ns / 1'000'000LL) % 1000);
    out[timestamp_length] = '.';
    out[timestamp_length + 1] = static_cast<char>('0' + milliseconds / 100);
    out[timestamp_length + 2] = static_cast<char>('0' + (milliseconds / 10) % 10);
    out[timestamp_length + 3] = static_cast<char>('0' + milliseconds % 10);
}

// Writes a text field if the report has it. A field with nothing after the equals sign is not valid FIX, so one that is
// present and empty is left out.
void push_optional_text(fix_codec::FixMessageWriter& writer, int tag, bool present, std::string_view value) {
    if (present && !value.empty()) {
        writer.push_back_field(tag, value);
    }
}

void fill_utc_timestamp(char* out, const pubsub_itc_fw::WallClock& clock) {
    fill_utc_timestamp_from(out, clock.now_ns());
}

// The fields of the standard header that both kinds of report carry.
void push_header(fix_codec::FixMessageWriter& writer, std::string_view msg_type, std::string_view sender_comp_id, std::string_view target_comp_id, int seq_num,
                 const pubsub_itc_fw::WallClock& wall_clock, bool poss_dup, int64_t orig_sending_time_ns, bool poss_resend,
                 std::string_view on_behalf_of_comp_id) {
    char timestamp_buffer[timestamp_length + 1];
    fill_utc_timestamp(timestamp_buffer, wall_clock);

    writer.push_back_field(Tag::MsgType, msg_type);
    writer.push_back_field(Tag::SenderCompID, sender_comp_id);
    writer.push_back_field(Tag::TargetCompID, target_comp_id);
    // A copy for a drop copy session names the comp id whose order the report answers.
    if (!on_behalf_of_comp_id.empty()) {
        writer.push_back_field(Tag::OnBehalfOfCompID, on_behalf_of_comp_id);
    }
    writer.push_back_field(Tag::MsgSeqNum, seq_num);
    writer.push_back_field(Tag::SendingTime, std::string_view{timestamp_buffer, timestamp_length});

    // Resent, not new. PossDupFlag is what stops a member treating a replayed report as a fresh event, and
    // OrigSendingTime is what lets it tell when the event actually happened: SendingTime is only when this copy left.
    if (poss_dup) {
        writer.push_back_field(Tag::PossDupFlag, 'Y');
        char orig_timestamp_buffer[timestamp_length + 1];
        fill_utc_timestamp_from(orig_timestamp_buffer, orig_sending_time_ns);
        writer.push_back_field(Tag::OrigSendingTime, std::string_view{orig_timestamp_buffer, timestamp_length});
    }
    // A new message carrying an event the member may already have been told about, which is what a matching engine
    // catching up on the venue's record produces: it cannot tell a record some earlier engine reported from one no
    // engine ever saw, so it reports every one and marks them all. PossResend asks the member to check the identifiers
    // rather than to assume a second event.
    if (poss_resend) {
        writer.push_back_field(Tag::PossResend, 'Y');
    }
    // A copy, not a report on an order of the drop copy session's own.
    if (!on_behalf_of_comp_id.empty()) {
        writer.push_back_field(Tag::CopyMsgIndicator, 'Y');
    }
}

} // namespaces

// -- Public encoder ------------------------------------------------------------

std::string_view encode_execution_report(const pubsub_itc_fw_app::ExecutionReportView& view, std::string_view sender_comp_id, std::string_view target_comp_id,
                                         int seq_num, const pubsub_itc_fw::WallClock& wall_clock, char* output_buffer, size_t output_buffer_size, bool poss_dup,
                                         int64_t orig_sending_time_ns, bool poss_resend, std::string_view on_behalf_of_comp_id) {
    // FixMessageWriter frames the message (BeginString, BodyLength, Checksum) into output_buffer and draws tag numbers
    // from the generated FIX dictionary. The returned view is the wire message; it does not start at output_buffer[0]
    // because the header is written backward into a reserved prefix.
    fix_codec::FixMessageWriter writer(output_buffer, output_buffer_size);
    push_header(writer, fix_codec::msg_type::ExecutionReport, sender_comp_id, target_comp_id, seq_num, wall_clock, poss_dup, orig_sending_time_ns, poss_resend,
                on_behalf_of_comp_id);

    if (view.has_cl_ord_id) {
        writer.push_back_field(Tag::ClOrdID, view.cl_ord_id);
    }
    if (view.has_orig_cl_ord_id) {
        writer.push_back_field(Tag::OrigClOrdID, view.orig_cl_ord_id);
    }
    writer.push_back_field(Tag::OrderID, view.order_id);
    writer.push_back_field(Tag::ExecID, view.exec_id);
    writer.push_back_field(Tag::ExecType, static_cast<char>(view.exec_type));
    writer.push_back_field(Tag::OrdStatus, static_cast<char>(view.ord_status));
    if (view.has_ord_rej_reason) {
        writer.push_back_field(Tag::OrdRejReason, static_cast<int>(view.ord_rej_reason));
    }
    // The fields of the order the member sent, so that it can check the order the venue holds (R-0238).
    push_optional_text(writer, Tag::Account, view.has_account, view.account);
    writer.push_back_field(Tag::Symbol, view.symbol);
    push_optional_text(writer, Tag::SecurityID, view.has_security_id, view.security_id);
    push_optional_text(writer, Tag::SecurityIDSource, view.has_security_id_source, view.security_id_source);
    writer.push_back_field(Tag::Side, static_cast<char>(view.side));
    // The presence flag alone is not enough. A request to cancel need not carry a quantity
    // (R-0144), and the matching engine copies the quantity into its report with the flag
    // set whether or not there was one, so a view reaches here holding an empty value.
    // "38=" with nothing after it is not a valid field, so check the value as well.
    if (view.has_order_qty && !view.order_qty.empty()) {
        writer.push_back_field(Tag::OrderQty, view.order_qty);
    }
    if (view.has_price) {
        writer.push_back_field(Tag::Price, view.price);
    }
    push_optional_text(writer, Tag::StopPx, view.has_stop_px, view.stop_px);
    if (view.has_ord_type) {
        writer.push_back_field(Tag::OrdType, static_cast<char>(view.ord_type));
    }
    push_optional_text(writer, Tag::ExecInst, view.has_exec_inst, view.exec_inst);
    push_optional_text(writer, Tag::ExDestination, view.has_ex_destination, view.ex_destination);
    push_optional_text(writer, Tag::MinQty, view.has_min_qty, view.min_qty);
    push_optional_text(writer, Tag::MaxFloor, view.has_max_floor, view.max_floor);
    // For a GoodTillDate order the expiry is one of the terms, and the report is where the member confirms that the venue
    // holds the one it sent.
    if (view.has_time_in_force) {
        writer.push_back_field(Tag::TimeInForce, static_cast<char>(view.time_in_force));
    }
    if (view.has_expire_time) {
        char expire_buffer[timestamp_length + 1];
        fill_utc_timestamp_from(expire_buffer, view.expire_time);
        writer.push_back_field(Tag::ExpireTime, std::string_view{expire_buffer, timestamp_length});
    }
    writer.push_back_field(Tag::CumQty, view.cum_qty);
    writer.push_back_field(Tag::LeavesQty, view.leaves_qty);
    if (!view.avg_px.empty()) {
        writer.push_back_field(Tag::AvgPx, view.avg_px);
    }
    // When the venue took the command the report answers. It is zero if the command reached the matching engine without a time.
    if (view.transact_time > 0) {
        char transact_time_buffer[timestamp_with_milliseconds_length];
        fill_utc_timestamp_with_milliseconds_from(transact_time_buffer, view.transact_time);
        writer.push_back_field(Tag::TransactTime, std::string_view{transact_time_buffer, timestamp_with_milliseconds_length});
    }
    // On a rejection, why the order was refused: without it the member learns only the OrdRejReason code, which for a reason
    // of the venue's own is Other. On an accepted order, the text the member sent with the order.
    push_optional_text(writer, Tag::Text, view.has_text, view.text);

    // Repeating groups the matching engine echoed onto the ER (NoUnderlyings, NoPartyIDs
    // with nested NoPartySubIDs). Emitted after the flat fields; each instance leads with
    // its delimiter tag (UnderlyingSymbol / PartyID / PartySubID). Tag numbers come from
    // the generated FIX dictionary. The gateway Tag enum only covers the flat ER fields.
    if (view.no_underlyings.size > 0) {
        writer.push_back_field(fix_codec::tag::NoUnderlyings, static_cast<int>(view.no_underlyings.size));
        for (size_t i = 0; i < view.no_underlyings.size; ++i) {
            const pubsub_itc_fw_app::UnderlyingsView& underlying = view.no_underlyings.data[i];
            if (underlying.has_underlying_symbol) {
                writer.push_back_field(fix_codec::tag::UnderlyingSymbol, underlying.underlying_symbol);
            }
            if (underlying.has_underlying_security_id) {
                writer.push_back_field(fix_codec::tag::UnderlyingSecurityID, underlying.underlying_security_id);
            }
            if (underlying.has_underlying_qty) {
                writer.push_back_field(fix_codec::tag::UnderlyingQty, underlying.underlying_qty);
            }
        }
    }
    if (view.no_party_i_ds.size > 0) {
        writer.push_back_field(fix_codec::tag::NoPartyIDs, static_cast<int>(view.no_party_i_ds.size));
        for (size_t i = 0; i < view.no_party_i_ds.size; ++i) {
            const pubsub_itc_fw_app::PartyIDsView& party = view.no_party_i_ds.data[i];
            if (party.has_party_id) {
                writer.push_back_field(fix_codec::tag::PartyID, party.party_id);
            }
            if (party.has_party_id_source) {
                writer.push_back_field(fix_codec::tag::PartyIDSource, static_cast<char>(party.party_id_source));
            }
            if (party.has_party_role) {
                writer.push_back_field(fix_codec::tag::PartyRole, static_cast<int>(party.party_role));
            }
            if (party.no_party_sub_i_ds.size > 0) {
                writer.push_back_field(fix_codec::tag::NoPartySubIDs, static_cast<int>(party.no_party_sub_i_ds.size));
                for (size_t j = 0; j < party.no_party_sub_i_ds.size; ++j) {
                    const pubsub_itc_fw_app::PartySubIDsView& sub = party.no_party_sub_i_ds.data[j];
                    if (sub.has_party_sub_id) {
                        writer.push_back_field(fix_codec::tag::PartySubID, sub.party_sub_id);
                    }
                    if (sub.has_party_sub_id_type) {
                        writer.push_back_field(fix_codec::tag::PartySubIDType, static_cast<int>(sub.party_sub_id_type));
                    }
                }
            }
        }
    }

    return writer.finish(); // empty view if the buffer overflowed
}

std::string_view encode_order_cancel_reject(const pubsub_itc_fw_app::ExecutionReportView& view, std::string_view sender_comp_id,
                                            std::string_view target_comp_id, int seq_num, const pubsub_itc_fw::WallClock& wall_clock, char* output_buffer,
                                            size_t output_buffer_size, bool poss_dup, int64_t orig_sending_time_ns, bool poss_resend,
                                            std::string_view on_behalf_of_comp_id) {
    fix_codec::FixMessageWriter writer(output_buffer, output_buffer_size);
    // The same header, for the same reasons, as encode_execution_report: a refused cancel can be resent to a member,
    // replayed by a matching engine catching up, or copied to a drop copy session, like any report.
    push_header(writer, fix_codec::msg_type::OrderCancelReject, sender_comp_id, target_comp_id, seq_num, wall_clock, poss_dup, orig_sending_time_ns,
                poss_resend, on_behalf_of_comp_id);

    writer.push_back_field(Tag::OrderID, view.order_id);
    if (view.has_cl_ord_id) {
        writer.push_back_field(Tag::ClOrdID, view.cl_ord_id);
    }
    writer.push_back_field(Tag::OrigClOrdID, view.orig_cl_ord_id);
    writer.push_back_field(Tag::OrdStatus, static_cast<char>(view.ord_status));
    // 1 = Order cancel request. The venue cannot yet amend an order, so the engine refuses only
    // cancels; an engine that refused an amend would report 2.
    writer.push_back_field(Tag::CxlRejResponseTo, '1');
    writer.push_back_field(Tag::CxlRejReason, static_cast<int>(fix_common::cancel_reject_reason_for(view)));
    if (view.has_text && !view.text.empty()) {
        writer.push_back_field(Tag::Text, view.text);
    }

    return writer.finish(); // empty view if the buffer overflowed
}

} // namespaces
