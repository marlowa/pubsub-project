// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include <binary_session.hpp>
#include <fix_orders.hpp>

#include "tools/PossibleRepeatReceived.hpp"

namespace binary_order_gateway::tests {

namespace {

template <typename MessageType> std::vector<uint8_t> encoded(const MessageType& message) {
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    // The first call says how much room the message needs, by reporting that it has none.
    static_cast<void>(encode(message, nullptr, 0, bytes_written, bytes_needed));
    std::vector<uint8_t> bytes(bytes_needed);
    EXPECT_TRUE(encode(message, bytes.data(), bytes.size(), bytes_written, bytes_needed));
    return bytes;
}

} // namespaces

TEST(PossibleRepeatTest, TheReportInsideIsTakenOutUnchanged) {
    const std::vector<uint8_t> report{1, 2, 3, 0, 255};
    pubsub_itc_fw_app::PossibleRepeat repeat{};
    repeat.report_pdu_id = pubsub_itc_fw_app::OrderCancelReject::message_pdu_id;
    repeat.report = pubsub_itc_fw_app::BytesView{report.data(), report.size()};
    int16_t pdu_id = pubsub_itc_fw_app::PossibleRepeat::message_pdu_id;
    std::vector<uint8_t> payload = encoded(repeat);
    EXPECT_TRUE(take_out_of_possible_repeat(pdu_id, payload));
    EXPECT_EQ(pdu_id, pubsub_itc_fw_app::OrderCancelReject::message_pdu_id);
    EXPECT_EQ(payload, report);
}

TEST(PossibleRepeatTest, AReportOnItsOwnIsLeftAsItIs) {
    const std::vector<uint8_t> report{1, 2, 3};
    int16_t pdu_id = pubsub_itc_fw_app::ExecutionReport::message_pdu_id;
    std::vector<uint8_t> payload = report;
    EXPECT_FALSE(take_out_of_possible_repeat(pdu_id, payload));
    EXPECT_EQ(pdu_id, pubsub_itc_fw_app::ExecutionReport::message_pdu_id);
    EXPECT_EQ(payload, report);
}

TEST(PossibleRepeatTest, OneThatCannotBeDecodedIsLeftAsItIs) {
    int16_t pdu_id = pubsub_itc_fw_app::PossibleRepeat::message_pdu_id;
    std::vector<uint8_t> payload{1, 2};
    EXPECT_FALSE(take_out_of_possible_repeat(pdu_id, payload));
    EXPECT_EQ(pdu_id, pubsub_itc_fw_app::PossibleRepeat::message_pdu_id);
    EXPECT_EQ(payload.size(), 2U);
}

} // namespaces
