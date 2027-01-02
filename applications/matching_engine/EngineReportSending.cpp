// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "EngineReportSending.hpp"
#include "HeldEngineReport.hpp"
#include "NumberedReports.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <optional>

#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/RequiredValue.hpp>
#include <venue_messages.hpp>

#include <fix_orders.hpp>

namespace matching_engine {

EngineReportSending::EngineReportSending(bool high_availability, EngineReportSendingLinksInterface& links, pubsub_itc_fw::QuillLogger& logger,
                                         int64_t kept_bytes, int64_t bytes_at_once)
    : high_availability_(high_availability)
    , links_(links)
    , logger_(logger)
    , bytes_at_once_(bytes_at_once)
    , numbered_(numbered_report_capacity, kept_bytes)
    , held_bytes_(static_cast<size_t>(kept_bytes)) {
    held_.reserve(held_report_capacity);
}

void EngineReportSending::connection_established(Sequencer sequencer, const pubsub_itc_fw::ConnectionID& connection) {
    Destination& destination = destination_of(sequencer);
    destination.connection = connection;
    destination.answered = false;
}

void EngineReportSending::connection_lost(Sequencer sequencer) {
    Destination& destination = destination_of(sequencer);
    destination.connection = pubsub_itc_fw::ConnectionID{};
    destination.answered = false;
}

void EngineReportSending::received_through(Sequencer sequencer, const NumberedReports::Position& position) {
    Destination& destination = destination_of(sequencer);
    if (!destination.connection.is_valid() || destination.answered) {
        return;
    }
    const bool of_the_process_before = !high_availability_ && !destination.answered_before;
    const NumberedReports::Position received = of_the_process_before ? NumberedReports::Position{} : position;
    destination.answered = true;
    destination.answered_before = true;
    destination.next = numbered_.first_after(received);
    waiting_for_connection_ = false;
    const std::optional<NumberedReports::Position>& last_overwritten = numbered_.last_overwritten();
    if (last_overwritten.has_value() && last_overwritten->is_after(received)) {
        links_.reports_lost(sequencer, received, *last_overwritten);
    }
    const int64_t to_send = numbered_.end() - destination.next;
    if (to_send > 0) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "EngineReportSending: the {} sequencer has received the reports through number {} under epoch {} -- sending it the {} later one(s)",
                   sequencer == Sequencer::primary ? "primary" : "secondary", received.number, received.epoch, to_send);
        links_.reports_released(pubsub_itc_fw_app::ReleaseReason::ConnectionMade, to_send);
        send_next(destination);
    }
}

void EngineReportSending::connection_written(const pubsub_itc_fw::ConnectionID& connection) {
    for (Destination* destination : {&primary_, &secondary_}) {
        if (destination->connection.is_valid() && destination->connection == connection) {
            send_next(*destination);
        }
    }
}

void EngineReportSending::send_to(Destination& destination, const HeldEngineReport& report, const std::optional<int64_t>& gateway_ingress_ns) {
    pubsub_itc_fw_app::WalRecord envelope{};
    envelope.seq_no = report.seq_no;
    envelope.produced_by_seq_no = report.produced_by_seq_no;
    envelope.pdu_id = static_cast<int16_t>(pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport);
    envelope.payload.data = report.bytes;
    envelope.payload.size = report.size;
    envelope.has_sender_comp_id = !report.session.empty();
    envelope.sender_comp_id = report.session.comp_id_view();
    envelope.has_origin_gateway_id = !report.session.empty();
    envelope.origin_gateway_id = report.session.protocol;
    envelope.poss_resend = report.poss_resend;
    envelope.has_gateway_ingress_ns = gateway_ingress_ns.has_value();
    envelope.gateway_ingress_ns = gateway_ingress_ns.value_or(0);
    envelope.has_report_engine_epoch = true;
    envelope.report_engine_epoch = report.report_engine_epoch;
    envelope.has_report_number = true;
    envelope.report_number = report.report_number;
    links_.send_report(destination.connection, report.seq_no, envelope);
    ++destination.next;
    sent_to_either_before_ = std::max(sent_to_either_before_, destination.next);
}

void EngineReportSending::send_next(Destination& destination) {
    if (!destination.answered) {
        return;
    }
    if (destination.next < numbered_.begin()) {
        // It reads so slowly that reports waiting for it were overwritten.
        const NumberedReports::Position lost = pubsub_itc_fw::required_value(numbered_.last_overwritten(), "EngineReportSending: the last report overwritten");
        links_.reports_lost(destination.sequencer, NumberedReports::Position{}, lost);
        destination.next = numbered_.begin();
    }
    int64_t bytes_sent = 0;
    for (int64_t sent = 0; sent < reports_at_once && bytes_sent < bytes_at_once_ && destination.next != numbered_.end(); ++sent) {
        const HeldEngineReport& report = numbered_.at(destination.next);
        bytes_sent += static_cast<int64_t>(report.size);
        // The time the member's order was read is left out: the round trip would measure the wait for a connection.
        send_to(destination, report, std::nullopt);
    }
}

void EngineReportSending::send_next_to_both() {
    send_next(primary_);
    send_next(secondary_);
}

bool EngineReportSending::store(const HeldEngineReport& report) {
    if (held_.size() == held_report_capacity || held_bytes_.size() - held_bytes_used_ < report.size) {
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

int64_t EngineReportSending::number(HeldEngineReport& report, int32_t epoch) {
    if (report_number_epoch_ != epoch) {
        report_number_epoch_ = epoch;
        report_number_ = 0;
    }
    report.report_engine_epoch = epoch;
    report.report_number = ++report_number_;
    return numbered_.add(report);
}

bool EngineReportSending::send(const Report& report, int32_t epoch, bool holding_until_entitled) {
    HeldEngineReport kept = held_report_of(report);
    if (holding_until_entitled) {
        if (held_.size() < max_held_reports && store(kept)) {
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

    const int64_t place = number(kept, epoch);
    bool sent = false;
    for (Destination* destination : {&primary_, &secondary_}) {
        // While earlier reports wait for this sequencer, this one waits behind them.
        if (destination->answered && destination->next == place) {
            send_to(*destination, kept, report.has_gateway_ingress_ns ? std::optional<int64_t>{report.gateway_ingress_ns} : std::nullopt);
            sent = true;
        }
    }
    if (!primary_.connection.is_valid() && !secondary_.connection.is_valid() && !waiting_for_connection_) {
        waiting_for_connection_ = true;
        PUBSUB_LOG_STR(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                       "EngineReportSending: no connection to a sequencer for reports -- acting on orders and keeping their reports until one is "
                       "established");
        links_.reports_held(static_cast<int64_t>(held()));
    }
    return sent;
}

void EngineReportSending::release_now_serving(int32_t epoch) {
    if (!held_.empty()) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info,
                   "EngineReportSending: releasing {} report(s) held while this instance was becoming current -- it now serves, so the members who placed "
                   "those orders are told",
                   held_.size());
        links_.reports_released(pubsub_itc_fw_app::ReleaseReason::NowServes, static_cast<int64_t>(held_.size()));
    }
    send_held(epoch);
}

void EngineReportSending::forget_held() {
    held_.clear();
    held_bytes_used_ = 0;
    overflowed_until_entitled_ = false;
    handed_over_report_lost_ = false;
}

void EngineReportSending::discard(const char* reason) {
    if (!held_.empty()) {
        PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "EngineReportSending: discarding {} held report(s) -- {}", held_.size(), reason);
        links_.reports_discarded(static_cast<int64_t>(held_.size()));
    }
    forget_held();
    numbered_.clear();
    sent_to_either_before_ = numbered_.end();
    primary_.next = numbered_.end();
    secondary_.next = numbered_.end();
}

void EngineReportSending::hold(const HeldEngineReport& report) {
    if (store(report) || handed_over_report_lost_) {
        return;
    }
    handed_over_report_lost_ = true;
    PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
               "EngineReportSending: a report kept while following did not fit among the {} report(s) held, in {} bytes -- it, and any later one "
               "that does not fit, is not sent",
               held_.size(), held_bytes_used_);
}

void EngineReportSending::send_held(int32_t epoch) {
    for (HeldEngineReport& held : held_) {
        static_cast<void>(number(held, epoch));
    }
    forget_held();
    send_next_to_both();
}

} // namespaces
