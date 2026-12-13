#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#include <pubsub_itc_fw/CommandIdentityInterface.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>

namespace pubsub_itc_fw::tests {

/// The type the tests give a record holding a command.
constexpr int16_t test_command_pdu_id = 1001;
/// The type the tests give a record that is not a command.
constexpr int16_t test_other_pdu_id = 1002;
/// The type the tests give a record that answers a command: its bytes are the command's record number, 8 bytes.
constexpr int16_t test_answer_pdu_id = 1003;
/// The type the tests give a record holding a cancel: its bytes are "CXL:", the cancel's identity, "|", and the identity
/// of the order it names, which may be empty.
constexpr int16_t test_cancel_pdu_id = 1004;

/// The type the tests give a record saying that a cancel was refused and its order may be sent another: its bytes are those
/// of the cancel's own record.
constexpr int16_t test_refusal_pdu_id = 1005;

/// The bytes of a test record holding the cancel @p identity of the order @p order_identity.
inline std::vector<uint8_t> test_cancel_bytes(std::string_view identity, std::string_view order_identity) {
    const std::string text = "CXL:" + std::string(identity) + "|" + std::string(order_identity);
    return std::vector<uint8_t>(text.begin(), text.end());
}

/// The bytes of a test record answering the command in record @p command_seq_no.
inline std::vector<uint8_t> test_answer_bytes(int64_t command_seq_no) {
    std::vector<uint8_t> bytes(sizeof(command_seq_no));
    std::memcpy(bytes.data(), &command_seq_no, sizeof(command_seq_no));
    return bytes;
}

/// The bytes of a test record holding the command @p identity: "CMD:" followed by the identity.
inline std::vector<uint8_t> test_command_bytes(std::string_view identity) {
    const std::string text = "CMD:" + std::string(identity);
    return std::vector<uint8_t>(text.begin(), text.end());
}

/**
 * @brief The tests' way of reading a command's identity: a record of type test_command_pdu_id whose bytes are
 *        "CMD:" followed by the identity; and a record of type test_answer_pdu_id answers the command whose record
 *        number its bytes hold.
 */
class TestCommandIdentity : public CommandIdentityInterface {
  public:
    [[nodiscard]] RecordIdentity identity_of(const WalEntryContents& entry, uint8_t* /*scratch*/, char* identity) const override {
        constexpr std::string_view prefix = "CMD:";
        if (entry.pdu_id == test_answer_pdu_id && entry.size == sizeof(int64_t)) {
            int64_t answers = 0;
            std::memcpy(&answers, entry.bytes, sizeof(answers));
            return RecordIdentity{0, answers};
        }
        if ((entry.pdu_id == test_cancel_pdu_id || entry.pdu_id == test_refusal_pdu_id) && entry.size > prefix.size()) {
            const std::string_view text(reinterpret_cast<const char*>(entry.bytes) + prefix.size(), entry.size - prefix.size());
            const size_t bar = text.find('|');
            if (bar == std::string_view::npos || bar == 0 || text.size() > max_identity_size + 1) {
                return {};
            }
            // The cancel's own identity, and straight after it the order's.
            std::memcpy(identity, text.data(), bar);
            std::memcpy(identity + bar, text.data() + bar + 1, text.size() - bar - 1);
            if (entry.pdu_id == test_refusal_pdu_id) {
                return RecordIdentity{0, 0, text.size() - bar - 1, false, bar};
            }
            return RecordIdentity{bar, 0, text.size() - bar - 1, true};
        }
        if (entry.pdu_id != test_command_pdu_id || entry.size <= prefix.size()) {
            return {};
        }
        if (std::memcmp(entry.bytes, prefix.data(), prefix.size()) != 0) {
            return {};
        }
        const size_t size = entry.size - prefix.size();
        if (size > max_identity_size) {
            return {};
        }
        std::memcpy(identity, entry.bytes + prefix.size(), size);
        return RecordIdentity{size, 0};
    }
};

} // namespaces
