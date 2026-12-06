#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/TopicPublisher.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>

#include <leader_follower.hpp>

namespace fix_common {

/**
 * @brief Reads what a topic record carries from an entry of the matching engine publisher's WAL.
 *
 * The publisher writes each record the sequencer sends it exactly as it arrives: the sequencer's envelope (WalRecord),
 * byte for byte, under the message type of the message inside it, so that a topic can choose its records by type
 * without decoding them. The envelope holds the message and who it concerns: the comp id the gateway authenticated
 * when the member's session logged on, which gateway protocol the session used, and whether the record repeats an
 * execution report the member may already have been told about. This reads them out, so that a subscriber, such as a
 * drop copy service, can tell whose order each execution report answers (docs/venue/drop_copy.md, section 6.2).
 *
 * The pointers in @p contents point into @p entry, so they are valid only as long as it is.
 *
 * @param[in]  entry    The WAL entry, read with read_wal_entry_contents.
 * @param[in]  arena    Scratch space for decoding the envelope.
 * @param[out] contents The message and who it concerns.
 * @return False if the entry's bytes are not an envelope that decodes.
 */
[[nodiscard]] inline bool published_record_from_envelope(const pubsub_itc_fw::WalEntryContents& entry, std::vector<uint8_t>& arena,
                                                         pubsub_itc_fw::PublishedRecordContents& contents) {
    pubsub_itc_fw::BumpAllocator allocator(arena.data(), arena.size());
    size_t arena_bytes_needed = 0;
    size_t bytes_consumed = 0;
    pubsub_itc_fw_app::WalRecordView envelope{};
    if (!pubsub_itc_fw_app::decode(envelope, entry.bytes, entry.size, bytes_consumed, allocator, arena_bytes_needed)) {
        return false;
    }
    contents = pubsub_itc_fw::PublishedRecordContents{};
    contents.payload = envelope.payload.data;
    contents.payload_size = envelope.payload.size;
    if (envelope.has_sender_comp_id) {
        contents.sender_comp_id = envelope.sender_comp_id;
    }
    contents.has_origin_gateway_id = envelope.has_origin_gateway_id;
    contents.origin_gateway_id = envelope.origin_gateway_id;
    contents.poss_resend = envelope.poss_resend;
    return true;
}

/**
 * @brief A TopicPublisher::RecordReader that uses published_record_from_envelope, with scratch space of its own.
 *
 * Each topic publisher is given its own, and all of them are called on the publisher's one thread.
 */
[[nodiscard]] inline pubsub_itc_fw::TopicPublisher::RecordReader make_envelope_record_reader(size_t arena_bytes) {
    auto arena = std::make_shared<std::vector<uint8_t>>(arena_bytes);
    return [arena](const pubsub_itc_fw::WalEntryContents& entry, pubsub_itc_fw::PublishedRecordContents& contents) {
        return published_record_from_envelope(entry, *arena, contents);
    };
}

} // namespaces
