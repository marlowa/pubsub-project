// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "EngineReportSending.hpp"
#include "HeldEngineReport.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

#include <leader_follower.hpp>
#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

#include <fix_orders.hpp>

namespace matching_engine {

EngineReportSending::EngineReportSending(bool secondary_expected, EngineReportSendingLinksInterface& links, pubsub_itc_fw::QuillLogger& logger)
    : secondary_expected_(secondary_expected), links_(links), logger_(logger), held_bytes_(held_byte_capacity) {
    held_.reserve(held_report_capacity);
}

void EngineReportSending::connection_established(Sequencer sequencer, const pubsub_itc_fw::ConnectionID& connection) {
    (sequencer == Sequencer::primary ? primary_ : secondary_) = connection;
}

void EngineReportSending::connection_lost(Sequencer sequencer) {
    (sequencer == Sequencer::primary ? primary_ : secondary_) = pubsub_itc_fw::ConnectionID{};
}

bool EngineReportSending::store(const HeldEngineReport& report) {
    if (held_.size() == held_report_capacity || held_byte_capacity - held_bytes_used_ < report.size) {
        return false;
    }
    HeldEngineReport stored = report;
    stored.bytes = held_bytes_.data() + held_bytes_used_;
    std::memcpy(held_bytes_.data() + held_bytes_used_, report.bytes, report.size);
    held_bytes_used_ += report.size;
    held_.push_back(stored);
    return true;
}

HeldEngineReport EngineReportSending::held_report_of(const Report& report) {
    HeldEngineReport held;
    held.bytes = report.bytes;
    held.size = report.size;
    held.seq_no = report.seq_no;
    held.produced_by_seq_no = report.produced_by_seq_no;
    held.session = *report.session;
    held.poss_resend = report.poss_resend;
    return held;
}

bool EngineReportSending::send(const Report& report, int32_t epoch, bool holding_until_entitled) {
    if (holding_until_entitled) {
        if (held_.size() < max_held_reports && store(held_report_of(report))) {
            return false;
        }
        if (!overflowed_until_entitled_) {
            overflowed_until_entitled_ = true;
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                       "EngineReportSending: {} reports held while waiting to be told what this instance may do, which is as many as are kept -- the rest "
                       "are sent as they are produced. A member may receive a report for an order this instance never serves; it is marked as a possible "
                       "repeat and can be discarded, which is the lesser harm",
                       held_.size());
        }
    }

    if (!primary_.is_valid() && !secondary_.is_valid()) {
        if (!waiting_for_connection_) {
            waiting_for_connection_ = true;
            PUBSUB_LOG_STR(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                           "EngineReportSending: no connection to a sequencer for reports -- acting on orders and holding their reports until one is "
                           "established");
            links_.reports_held(static_cast<int64_t>(held_.size()) + 1);
        }
        const bool held = held_.size() < max_held_reports && store(held_report_of(report));
        if (!held && !overflowed_without_connection_) {
            overflowed_without_connection_ = true;
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                       "EngineReportSending: {} reports held with no connection to a sequencer, which is as many as are kept -- later reports are lost "
                       "until a connection is established",
                       held_.size());
        }
        return false;
    }

    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = report.seq_no;
    envelope.produced_by_seq_no = report.produced_by_seq_no;
    envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
    envelope.payload.data = report.bytes;
    envelope.payload.size = report.size;
    envelope.has_sender_comp_id = !report.session->empty();
    envelope.sender_comp_id = report.session->comp_id_view();
    envelope.has_origin_gateway_id = !report.session->empty();
    envelope.origin_gateway_id = report.session->protocol;
    envelope.poss_resend = report.poss_resend;
    envelope.has_gateway_ingress_ns = report.has_gateway_ingress_ns;
    envelope.gateway_ingress_ns = report.gateway_ingress_ns;
    number(envelope, epoch);
    if (primary_.is_valid()) {
        links_.send_report(primary_, report.seq_no, envelope);
    }
    if (secondary_.is_valid()) {
        links_.send_report(secondary_, report.seq_no, envelope);
    }
    return true;
}

void EngineReportSending::release_now_serving(int32_t epoch) {
    if (held_.empty()) {
        overflowed_until_entitled_ = false;
        overflowed_without_connection_ = false;
        waiting_for_connection_ = false;
        return;
    }
    // With no connection to a sequencer the reports would go nowhere, so they stay held until one is established, when
    // release_for_connection sends them.
    if (!primary_.is_valid() && !secondary_.is_valid()) {
        return;
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "EngineReportSending: releasing {} report(s) held while this instance was becoming current -- it now serves, so the members who placed "
               "those orders are told",
               held_.size());
    links_.reports_released(pubsub_itc_fw_app::ReleaseReason::NowServes, static_cast<int64_t>(held_.size()));
    send_held(primary_.is_valid(), secondary_.is_valid(), epoch);
}

void EngineReportSending::release_for_connection(int32_t epoch, bool holding_until_entitled) {
    // Reports held while the engine waits to be told whether it may serve stay held until it is told. Any others go
    // now: those held for want of a connection, and those of an engine told it may serve while it had no connection.
    if (held_.empty() || holding_until_entitled) {
        return;
    }
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
               "EngineReportSending: a connection to a sequencer for reports is established -- sending {} report(s) held without one", held_.size());
    links_.reports_released(pubsub_itc_fw_app::ReleaseReason::ConnectionMade, static_cast<int64_t>(held_.size()));
    send_held(primary_.is_valid(), secondary_.is_valid(), epoch);
}

void EngineReportSending::discard(const char* reason) {
    if (held_.empty()) {
        overflowed_until_entitled_ = false;
        overflowed_without_connection_ = false;
        return;
    }
    // Said plainly rather than dropped quietly. These are reports a member would have received had this instance gone
    // the other way, and an operator reconciling a member's day against this log should be able to see that they were
    // not sent, and why.
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "EngineReportSending: discarding {} held report(s) -- {}", held_.size(), reason);
    links_.reports_discarded(static_cast<int64_t>(held_.size()));
    held_.clear();
    held_bytes_used_ = 0;
    overflowed_until_entitled_ = false;
    overflowed_without_connection_ = false;
    handed_over_report_lost_ = false;
}

void EngineReportSending::hold(const HeldEngineReport& report) {
    if (store(report) || handed_over_report_lost_) {
        return;
    }
    // Not expected: the store has room for every report the engine can keep while following. Said once rather than
    // dropped quietly, since a member may then not receive a report.
    handed_over_report_lost_ = true;
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "EngineReportSending: a report kept while following did not fit among the {} report(s) held, in {} bytes -- it, and any later one "
               "that does not fit, is not sent",
               held_.size(), held_bytes_used_);
}

void EngineReportSending::send_held_on_the_connections_up(int32_t epoch) {
    if (!held_.empty() && (primary_.is_valid() || secondary_.is_valid())) {
        send_held(primary_.is_valid(), secondary_.is_valid(), epoch);
    }
}

void EngineReportSending::send_held(bool to_primary, bool to_secondary, int32_t epoch) {
    // Each report goes to each sequencer, as a report sent at once does, but a connection may come up after the others:
    // so each held report records which connections it has been sent on, is sent on each as it becomes available, and
    // is kept until it has been sent on every connection there is. It keeps the number it was given when first sent, so
    // that both sequencers see the same number for it (docs/bug_list.md, BUG-0120).
    for (HeldEngineReport& held : held_) {
        pubsub_itc_fw_app::WalRecord envelope{};
        envelope.seq_no = held.seq_no;
        envelope.produced_by_seq_no = held.produced_by_seq_no;
        envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
        envelope.payload.data = held.bytes;
        envelope.payload.size = held.size;
        envelope.has_sender_comp_id = !held.session.empty();
        envelope.sender_comp_id = held.session.comp_id_view();
        envelope.has_origin_gateway_id = !held.session.empty();
        envelope.origin_gateway_id = held.session.protocol;
        envelope.poss_resend = held.poss_resend;
        if (held.numbered) {
            envelope.has_report_engine_epoch = true;
            envelope.report_engine_epoch = held.report_engine_epoch;
            envelope.has_report_number = true;
            envelope.report_number = held.report_number;
        } else {
            number(envelope, epoch);
            held.numbered = true;
            held.report_engine_epoch = envelope.report_engine_epoch;
            held.report_number = envelope.report_number;
        }
        if (to_primary && !held.sent_to_primary) {
            links_.send_report(primary_, held.seq_no, envelope);
            held.sent_to_primary = true;
        }
        if (to_secondary && !held.sent_to_secondary) {
            links_.send_report(secondary_, held.seq_no, envelope);
            held.sent_to_secondary = true;
        }
    }
    // Those sent on every connection expected leave the store, and those still waiting move, with their bytes, to its front.
    // Every held report has just been sent on the same connections, so in practice all leave or none do.
    const bool secondary_expected = secondary_expected_;
    size_t kept = 0;
    size_t kept_bytes = 0;
    for (const HeldEngineReport& held : held_) {
        if (held.sent_to_primary && (held.sent_to_secondary || !secondary_expected)) {
            continue;
        }
        HeldEngineReport moved = held;
        std::memmove(held_bytes_.data() + kept_bytes, held.bytes, held.size);
        moved.bytes = held_bytes_.data() + kept_bytes;
        kept_bytes += held.size;
        held_[kept++] = moved;
    }
    held_.resize(kept);
    held_bytes_used_ = kept_bytes;
    if (held_.empty()) {
        overflowed_until_entitled_ = false;
        overflowed_without_connection_ = false;
        waiting_for_connection_ = false;
    }
}

void EngineReportSending::number(pubsub_itc_fw_app::WalRecord& envelope, int32_t epoch) {
    // Where this report stands in the reports this engine sends, so that the leading sequencer can say how far it has
    // forwarded them and a follower can discard the copies it keeps (docs/bug_list.md, BUG-0116). Numbered as it is
    // sent, so the numbers follow the order the sequencers receive the reports in. A new leadership numbers from 1 again
    // under its higher epoch.
    if (report_number_epoch_ != epoch) {
        report_number_epoch_ = epoch;
        report_number_ = 0;
    }
    envelope.has_report_engine_epoch = true;
    envelope.report_engine_epoch = epoch;
    envelope.has_report_number = true;
    envelope.report_number = ++report_number_;
}

} // namespaces
