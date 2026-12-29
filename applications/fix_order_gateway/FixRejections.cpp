// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixRejections.hpp"

#include <string>
#include <string_view>

#include <fix_codec/fix_dictionary.hpp>
#include <fix_orders.hpp>

namespace fix_order_gateway {

FixMessage make_reject_execution_report(std::string_view order_id, std::string_view exec_id, std::string_view cl_ord_id, std::string_view symbol,
                                        std::string_view side_str, std::string_view order_qty, std::string_view reason,
                                        pubsub_itc_fw_app::OrdRejReason ord_rej_reason) {
    FixMessage execution_report;
    execution_report.set(Tag::MsgType, MsgType::ExecutionReport);
    execution_report.set(Tag::OrderID, order_id);
    execution_report.set(Tag::ExecID, exec_id);
    execution_report.set(Tag::ExecType, std::string(1, '8'));  // 150 = 8 Rejected
    execution_report.set(Tag::OrdStatus, std::string(1, '8')); //  39 = 8 Rejected
    execution_report.set(Tag::ClOrdID, cl_ord_id);
    execution_report.set(Tag::Symbol, symbol);
    if (!side_str.empty()) {
        execution_report.set(Tag::Side, side_str);
    }
    if (!order_qty.empty()) {
        execution_report.set(Tag::OrderQty, order_qty);
        execution_report.set(Tag::LeavesQty, std::string("0"));
        execution_report.set(Tag::CumQty, std::string("0"));
    }
    execution_report.set(Tag::OrdRejReason, static_cast<int>(ord_rej_reason));
    execution_report.set(Tag::Text, reason);
    return execution_report;
}

FixMessage make_request_reject(std::string_view ref_seq_num, std::string_view ref_msg_type, int ref_tag, int session_reject_reason, std::string_view text) {
    FixMessage reject;
    reject.set(Tag::MsgType, MsgType::Reject);
    reject.set(Tag::RefSeqNum, ref_seq_num);
    reject.set(Tag::RefMsgType, ref_msg_type);
    if (ref_tag != 0) {
        reject.set(Tag::RefTagID, ref_tag); // NOLINT(readability-suspicious-call-argument) -- the tag, then its value
    }
    reject.set(Tag::SessionRejectReason, session_reject_reason);
    reject.set(Tag::Text, text);
    return reject;
}

FixMessage make_business_reject(std::string_view ref_seq_num, std::string_view ref_msg_type, int reason, std::string_view text) {
    FixMessage reject;
    reject.set(Tag::MsgType, MsgType::BusinessMessageReject);
    reject.set(Tag::RefSeqNum, ref_seq_num.empty() ? std::string_view("0") : ref_seq_num);
    reject.set(Tag::RefMsgType, ref_msg_type);
    reject.set(Tag::BusinessRejectReason, reason);
    reject.set(Tag::Text, text);
    return reject;
}

bool is_answered_when_unsupported(std::string_view msg_type) {
    return msg_type != MsgType::Reject && msg_type != MsgType::BusinessMessageReject;
}

} // namespaces
