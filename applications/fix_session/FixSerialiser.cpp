// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "FixSerialiser.hpp"
#include "FixMessage.hpp"

#include <array>
#include <cstddef>
#include <ctime>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fix_codec/FixMessageWriter.hpp>
#include <fix_codec/fix_dictionary.hpp>
#include <pubsub_itc_fw/WallClock.hpp>

namespace fix_session {

namespace {

// Session-level tags the serialiser writes itself (MsgType, SenderCompID,
// TargetCompID, MsgSeqNum, SendingTime) or that FixMessageWriter frames
// (BeginString, BodyLength, Checksum). Any of these set on the FixMessage by a
// caller is skipped when its application fields are emitted, so they are never
// written twice.
bool is_session_managed_tag(int tag) {
    return tag == Tag::BeginString || tag == Tag::BodyLength || tag == Tag::Checksum || tag == Tag::MsgType || tag == Tag::SenderCompID ||
           tag == Tag::TargetCompID || tag == Tag::MsgSeqNum || tag == Tag::SendingTime;
}

// Starting size for the wire buffer -- NOT a cap. Comfortably larger than the common
// session/admin message; grow-and-retry handles a larger one (e.g. a reject with long
// Text) rather than a fixed cap that would silently emit an empty message on overflow.
constexpr size_t serialise_initial_buffer_size = 512;
// Sanity ceiling for the grow-and-retry loop: a session/admin message larger than this
// is a bug, not a real message.
constexpr size_t serialise_max_buffer_size = 64 * 1024;

} // namespaces

FixSerialiser::FixSerialiser(std::string sender_comp_id, std::string target_comp_id, const pubsub_itc_fw::WallClock& wall_clock)
    : sender_comp_id_(std::move(sender_comp_id)), target_comp_id_(std::move(target_comp_id)), wall_clock_(wall_clock) {}

std::string FixSerialiser::serialise(const FixMessage& message, int seq_num) const {
    return serialise(message, seq_num, target_comp_id_);
}

std::string FixSerialiser::serialise(const FixMessage& message, int seq_num, const std::string& target_comp_id) const {
    // FixMessageWriter frames the message (BeginString, BodyLength, Checksum) and
    // draws tag numbers from the generated FIX dictionary, so there is no
    // hand-maintained field list or checksum arithmetic here. It returns an empty view
    // on overflow, so encode into a buffer that grows and retries -- a fixed cap could
    // silently emit an empty session/reject message (reject Text is variable). Session
    // messages are infrequent, so the transient buffer is not on the order hot path.
    std::vector<char> buffer(serialise_initial_buffer_size);
    while (true) {
        fix_codec::FixMessageWriter writer(buffer.data(), buffer.size());

        writer.push_back_field(Tag::MsgType, message.msg_type());
        writer.push_back_field(Tag::SenderCompID, sender_comp_id_);
        writer.push_back_field(Tag::TargetCompID, target_comp_id);
        writer.push_back_field(Tag::MsgSeqNum, seq_num);
        writer.push_back_field(Tag::SendingTime, current_utc_timestamp());

        // Every application field the caller set, in the order it was set.
        for (const FixMessage::Field& field : message.fields()) {
            if (!is_session_managed_tag(field.first)) {
                writer.push_back_field(field.first, field.second);
            }
        }

        const std::string_view wire = writer.finish();
        if (!wire.empty()) {
            return std::string(wire);
        }
        if (buffer.size() >= serialise_max_buffer_size) {
            return {}; // pathologically large message (a bug): caller sends nothing
        }
        buffer.resize(buffer.size() * 2);
    }
}

std::string FixSerialiser::current_utc_timestamp() const {
    const auto t = static_cast<std::time_t>(wall_clock_.now_ns() / 1'000'000'000LL);
    struct tm utc_tm {};
    gmtime_r(&t, &utc_tm);
    std::array<char, 20> timestamp_buffer{};
    // strftime returns 0, and the buffer's contents are then undefined, only for a year of more than four digits.
    const size_t length = std::strftime(timestamp_buffer.data(), timestamp_buffer.size(), "%Y%m%d-%H:%M:%S", &utc_tm);
    return {timestamp_buffer.data(), length};
}

} // namespaces
