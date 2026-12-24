// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "InboundSequence.hpp"
#include "FixMessage.hpp"

#include <charconv>
#include <string_view>
#include <system_error>

#include <fix_codec/fix_dictionary.hpp>

namespace fix_session {

namespace {

// Reads @p field as a positive number, or gives 0.
int positive_number_or_zero(std::string_view field) {
    int number = 0;
    if (field.empty() || std::from_chars(field.data(), field.data() + field.size(), number).ec != std::errc{} || number <= 0) {
        return 0;
    }
    return number;
}

bool is_yes(std::string_view flag) {
    return flag == "Y" || flag == "y";
}

} // namespaces

int inbound_seq_num_of(const ParsedFixMessage& message) {
    return positive_number_or_zero(message.get(Tag::MsgSeqNum));
}

int new_seq_no_of(const ParsedFixMessage& message) {
    return positive_number_or_zero(message.get(Tag::NewSeqNo));
}

bool is_gap_fill(const ParsedFixMessage& message) {
    return is_yes(message.get(Tag::GapFillFlag));
}

InboundSequence classify_inbound_sequence(int expected_inbound_seq_num, const ParsedFixMessage& message) {
    const int seq_num = inbound_seq_num_of(message);
    if (seq_num == 0) {
        return InboundSequence::Unnumbered;
    }
    if (seq_num == expected_inbound_seq_num) {
        return InboundSequence::InSequence;
    }
    if (seq_num > expected_inbound_seq_num) {
        return InboundSequence::Gap;
    }
    return is_yes(message.get(Tag::PossDupFlag)) ? InboundSequence::Duplicate : InboundSequence::TooLow;
}

} // namespaces
