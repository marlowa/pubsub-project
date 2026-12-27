#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/*
 * PduParser is responsible for the receive side of the TCP framing layer.
 *
 * It reads bytes from a ByteStreamInterface and reassembles complete PDU frames
 * from the byte stream. Because TCP is a stream protocol, a single recv() call
 * may deliver a partial header, a partial payload, multiple frames, or any
 * combination.
 *
 * Zero-copy receive strategy:
 *   PduParser reads in two phases to avoid copying payload bytes:
 *
 *   Phase 1 -- header:
 *     Bytes are accumulated into a small fixed header_buffer_ of sizeof(PduHeader) bytes
 *     until a complete 24-byte PduHeader has arrived. The canary is validated.
 *
 *   Phase 2 -- payload:
 *     Once the payload size is known from the header, PduParser allocates a slab
 *     chunk of exactly byte_count bytes from the ExpandableSlabAllocator. Payload
 *     bytes from the socket are read directly into that slab chunk -- no intermediate
 *     buffer, no copy.
 *
 *   On a complete frame:
 *     A FrameworkPdu EventMessage is dispatched to the target ApplicationThread.
 *     The EventMessage carries the slab pointer, the payload size, and the slab_id.
 *
 *   The ApplicationThread owns the slab chunk from the moment it dequeues the
 *   EventMessage. It must call:
 *
 *       reactor.inbound_slab_allocator().deallocate(message.slab_id(), message.payload())
 *
 *   after it has finished processing the payload. Failure to do so leaks the chunk.
 *   ApplicationThread provides a release_pdu_payload() helper to make this explicit.
 *
 * On peer disconnect (recv returns 0):
 *   The disconnect callback is invoked so the reactor can clean up.
 *
 * Threading model:
 *   All methods must be called from the reactor thread only.
 *
 * Ownership:
 *   PduParser does not own the ByteStreamInterface, ApplicationThread, or
 *   ExpandableSlabAllocator. The caller is responsible for their lifetimes.
 */

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ByteStreamInterface.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Zero-copy receive-side framing layer for PDU reassembly over TCP.
 *
 * Reads the PduHeader into a small fixed buffer, then allocates a slab chunk
 * and reads the payload directly into it. Dispatches complete PDU frames to
 * the target ApplicationThread as FrameworkPdu EventMessages carrying the
 * slab-allocated payload pointer and slab_id.
 *
 * The ApplicationThread is responsible for freeing each payload chunk after
 * processing by calling release_pdu_payload() or deallocating directly.
 */
class PduParser {
  public:
    /// The most complete messages one call of receive() dispatches. A peer that keeps the socket full would otherwise
    /// hold the reactor in one call for as long as it did, so that the reactor served none of its other connections,
    /// timers or commands (docs/bug_list.md, BUG-0238). Epoll here is level-triggered, so a socket left with data is
    /// reported again at once. The same bound as the reactor's commands per pass and epoll events per call, so that one
    /// connection gets no more of a pass than any other source.
    static constexpr int messages_per_receive = 64;

    ~PduParser() = default;

    /**
     * @brief Constructs a PduParser.
     *
     * @param[in] stream             The underlying non-blocking byte stream. Must outlive this object.
     * @param[in] target_thread      The ApplicationThread to which complete PDUs are dispatched.
     * @param[in] slab_allocator     The slab allocator used to allocate payload chunks. Must outlive this object.
     * @param[in] logger             A reference to the logger, used when dumping PDU
     * @param[in] disconnect_handler Called when the peer closes the connection gracefully.
     * @param[in] connection_id      The ConnectionID of the connection this parser is serving.
     *                               Carried in every FrameworkPdu EventMessage so that
     *                               on_framework_pdu_message() can identify the source connection.
     */
    PduParser(ByteStreamInterface& stream, ApplicationThread& target_thread, ExpandableSlabAllocator& slab_allocator, QuillLogger& logger,
              std::function<void()> disconnect_handler, ConnectionID connection_id);

    PduParser(const PduParser&) = delete;
    PduParser& operator=(const PduParser&) = delete;

    /**
     * @brief Reads available bytes from the stream and dispatches any complete frames.
     *
     * Must be called by the reactor when the socket is readable (EPOLLIN).
     * May dispatch zero, one, or several FrameworkPdu events in a single call
     * if several complete frames are available in the stream, but no more than
     * messages_per_receive: it then returns with the rest left in the socket.
     *
     * With a limit on the messages waiting (set_messages_waiting_limit), it stops
     * reading at the end of the message that reaches the limit, and the caller
     * must then stop watching the socket for incoming data until the application
     * thread asks for reading again (stopped_for_messages_waiting()).
     *
     * @return A tuple of { success, error_string }.
     *         success is false if the connection must be closed (canary mismatch,
     *         slab allocation failure, read error, or peer disconnect).
     */
    [[nodiscard]] std::tuple<bool, std::string> receive();

    /**
     * @brief Limits how many messages from this connection may wait in the target thread's queue
     *        (docs/framework/bounding_messages_waiting.md). Set once, for the life of the connection.
     * @param[in] limit Shared with the target thread, which counts the messages it takes.
     */
    void set_messages_waiting_limit(std::shared_ptr<MessagesWaitingLimit> limit) {
        messages_waiting_limit_ = std::move(limit);
    }

    /// Whether a limit on the messages waiting has been set.
    [[nodiscard]] bool counts_messages_waiting() const {
        return messages_waiting_limit_ != nullptr;
    }

    /// Whether reading is stopped because the limit's worth of messages are waiting in the target thread's queue.
    [[nodiscard]] bool stopped_for_messages_waiting() const {
        return messages_waiting_limit_ != nullptr && messages_waiting_limit_->stopped();
    }

  private:
    [[nodiscard]] bool has_complete_header() const;
    // Puts the message on the target thread's queue; true if the limit on the messages waiting says to stop reading.
    [[nodiscard]] bool dispatch_pdu(SlabHandle slab_id, void* payload_chunk);
    void reset_header();

    ByteStreamInterface& stream_;
    ApplicationThread& target_thread_;
    ExpandableSlabAllocator& slab_allocator_;
    QuillLogger& logger_;
    std::function<void()> disconnect_handler_;
    ConnectionID connection_id_;

    // Fixed small buffer for the 24-byte frame header only.
    std::array<uint8_t, sizeof(PduHeader)> header_buffer_;
    size_t header_bytes_{0};
    bool header_validated_{false};
    uint32_t current_payload_size_{0};
    int16_t current_pdu_id_{0};
    int64_t current_seq_no_{0};

    // Slab chunk allocated for the current in-progress payload.
    // Non-null only while a payload is being received.
    void* payload_chunk_{nullptr};
    SlabHandle payload_slab_id_{invalid_slab_handle};
    size_t payload_bytes_received_{0};

    // Shared with the target thread; null when the connection is not limited.
    std::shared_ptr<MessagesWaitingLimit> messages_waiting_limit_;
};

} // namespaces
