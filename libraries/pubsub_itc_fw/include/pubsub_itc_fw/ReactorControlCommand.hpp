#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include <fmt/format.h>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>
#include <pubsub_itc_fw/MessagesWaitingLimit.hpp>
#include <pubsub_itc_fw/SendLatencyClass.hpp>
#include <pubsub_itc_fw/ServiceID.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerID.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace pubsub_itc_fw {

/**
 * @brief A command sent from an ApplicationThread to the Reactor via the
 *        lock-free command queue.
 *
 * All socket I/O and timer management is performed exclusively by the reactor
 * thread. ApplicationThreads request these operations by enqueuing a
 * ReactorControlCommand and signalling the reactor's wakeup_fd.
 *
 * Each CommandTag has a dedicated set of payload fields. Fields that do not
 * belong to a given tag are ignored by the reactor.
 *
 * Tag / payload field mapping:
 *
 *   CreateTimer    -- owner_thread_id_, timer_id_, timer_type_, waiting_ring_arming_number_
 *   StartTimer     -- owner_thread_id_, timer_id_, interval_, timer_arming_number_
 *   StopTimer      -- owner_thread_id_, timer_id_
 *   Connect        -- requesting_thread_id_, service_id_
 *   ConnectNow     -- service_id_
 *   Disconnect     -- connection_id_
 *   CloseAndReconnect -- connection_id_
 *   SendPdu        -- connection_id_, allocator_, slab_id_, pdu_chunk_ptr_, pdu_byte_count_
 *   SendRaw        -- connection_id_, allocator_, slab_id_, raw_chunk_ptr_, raw_byte_count_
 *   CommitRawBytes -- connection_id_, bytes_consumed_
 *   PauseReading   -- connection_id_
 *   ResumeReading  -- connection_id_
 *   LimitMessagesWaiting -- connection_id_, messages_waiting_limit_
 *   ReadAgainAfterMessagesTaken -- connection_id_
 *   RequestWritableNotification -- connection_id_, requesting_thread_id_ (zero for the connection's owner)
 *
 * SendPdu vs SendRaw:
 *   SendPdu is for framework-native PDU connections (PduProtocolHandler). The
 *   reactor prepends a PduHeader and the total wire size is
 *   sizeof(PduHeader) + pdu_byte_count_.
 *
 *   SendRaw is for raw-bytes connections (RawBytesProtocolHandler). The chunk
 *   contains the complete outbound bytes exactly as they should appear on the
 *   wire. No header is prepended. The total wire size is raw_byte_count_.
 */
class ReactorControlCommand {
  public:
    enum CommandTag : uint8_t {
        CreateTimer,                 ///< Make a timer's descriptor, unarmed (owner_thread_id_, timer_id_, timer_type_, waiting_ring_arming_number_).
        StartTimer,                  ///< Arm a timer's descriptor (owner_thread_id_, timer_id_, interval_, timer_arming_number_).
        StopTimer,                   ///< Disarm a timer's descriptor (owner_thread_id_, timer_id_).
        Connect,                     ///< Request the reactor to establish an outbound TCP connection.
        ConnectNow,                  ///< Make a service's waiting attempt to connect again at once (service_id_).
        Disconnect,                  ///< Request the reactor to close an established connection.
        CloseAndReconnect,           ///< Close an outbound connection and connect to its service again (connection_id_).
        SendPdu,                     ///< Request the reactor to send a framed PDU on a PDU connection.
        SendRaw,                     ///< Request the reactor to send raw bytes on a raw-bytes connection.
        CommitRawBytes,              ///< Notify the reactor that the application has consumed N bytes from
                                     ///< the MirroredBuffer of a RawBytesProtocolHandler connection.
        DeliverRawBytesAgain,        ///< Post again, as one event, a raw-bytes connection's bytes not yet
                                     ///< committed (connection_id_).
        RequestWritableNotification, ///< Request a one-shot ConnectionWritable event when the connection
                                     ///< can accept another outbound frame (connection_id_).
        PauseReading,                ///< Stop watching a connection for incoming data (connection_id_).
        ResumeReading,               ///< Watch a connection for incoming data again (connection_id_).
        LimitMessagesWaiting,        ///< Limit a connection's messages waiting in its thread's queue
                                     ///< (connection_id_, messages_waiting_limit_).
        ReadAgainAfterMessagesTaken  ///< The thread has taken enough of a connection's waiting messages: read it
                                     ///< again, if nothing else stops it (connection_id_).
    };

  public:
    explicit ReactorControlCommand(CommandTag tag) : tag_(tag) {}

    [[nodiscard]] CommandTag as_tag() const {
        return tag_;
    }

    /**
     * @brief The slab chunk this command owns, whichever field carries it.
     *
     * SendPdu keeps the chunk in pdu_chunk_ptr_ and SendRaw keeps it in
     * raw_chunk_ptr_, and each leaves the other null. Anything that has to
     * release a command's chunk without knowing which kind it is -- a
     * connection torn down while the command is stashed, waiting for the
     * socket to drain -- must ask here rather than read a field and hope.
     * Reading the wrong one yields nullptr, which deallocate refuses, and
     * BUG-0079 is what that cost: the FIX order gateway stopped, because
     * every byte it sends a member is sent raw.
     *
     * @return The chunk pointer for this command's tag, or nullptr for a tag
     *         that owns no chunk.
     */
    [[nodiscard]] void* chunk_ptr() const {
        if (tag_ == SendRaw) {
            return raw_chunk_ptr_;
        }
        if (tag_ == SendPdu) {
            return pdu_chunk_ptr_;
        }
        return nullptr;
    }

    [[nodiscard]] std::string as_string() const {
        if (tag_ == CreateTimer) {
            return "CreateTimer";
        }
        if (tag_ == StartTimer) {
            return "StartTimer";
        }
        if (tag_ == StopTimer) {
            return "StopTimer";
        }
        if (tag_ == Connect) {
            return "Connect";
        }
        if (tag_ == ConnectNow) {
            return "ConnectNow";
        }
        if (tag_ == Disconnect) {
            return "Disconnect";
        }
        if (tag_ == CloseAndReconnect) {
            return "CloseAndReconnect";
        }
        if (tag_ == SendPdu) {
            return "SendPdu";
        }
        if (tag_ == SendRaw) {
            return "SendRaw";
        }
        if (tag_ == CommitRawBytes) {
            return "CommitRawBytes";
        }
        if (tag_ == DeliverRawBytesAgain) {
            return "DeliverRawBytesAgain";
        }
        if (tag_ == RequestWritableNotification) {
            return "RequestWritableNotification";
        }
        if (tag_ == PauseReading) {
            return "PauseReading";
        }
        if (tag_ == ResumeReading) {
            return "ResumeReading";
        }
        if (tag_ == LimitMessagesWaiting) {
            return "LimitMessagesWaiting";
        }
        if (tag_ == ReadAgainAfterMessagesTaken) {
            return "ReadAgainAfterMessagesTaken";
        }
        return fmt::format("unknown ({})", static_cast<int>(tag_));
    }

    [[nodiscard]] bool is_equal(const ReactorControlCommand& rhs) const {
        return tag_ == rhs.tag_;
    }

  public:
    // The fields below are what a command carries: the thread that sends it fills in those its tag uses, and the reactor
    // reads them. Nothing about them has to stay consistent with anything else, so accessors would add nothing. Only the
    // tag is private, because chunk_ptr() decides from it which field holds the slab chunk.
    // NOLINTBEGIN(cppcoreguidelines-non-private-member-variables-in-classes,misc-non-private-member-variables-in-classes)

    /**
     * @brief When an application thread put this command on the reactor's queue.
     *
     * Nanoseconds on the same monotonic clock the rest of the framework reads, set by
     * Reactor::enqueue_control_command and read once by the reactor when it picks the command
     * up. The difference is how long the command waited, which is the half of a component's
     * inter-thread hand-off that leads out of it.
     *
     * The other half, a message arriving at an application thread, is measured by
     * itc_queue_latency_nanoseconds. Every message leaving a component crosses both, so
     * neither figure describes a whole hand-off on its own.
     *
     * Zero means the command was built without going through enqueue_control_command, which
     * happens in tests. The reactor counts those separately rather than recording a duration
     * measured from the monotonic epoch.
     */
    int64_t enqueued_ns_{0};

    /**
     * @brief Whether something waits for this send to arrive; see SendLatencyClass.
     *
     * Set by the sending thread, and used only to decide which of two histograms records how
     * long the command waited for the reactor and how long the reactor took over it. It never
     * changes what is sent or where it goes. Held as the tag rather than the class so that the
     * command stays default-constructible field by field.
     */
    SendLatencyClass::SendLatencyClassTag latency_class_{SendLatencyClass::Routine};

    // CreateTimer / StartTimer / StopTimer payload fields

    ThreadID owner_thread_id_{};
    TimerID timer_id_{};
    std::chrono::microseconds interval_{0};
    TimerType timer_type_{TimerType::SingleShot};
    // The owning thread's count of the timer's starts and stops, which the reactor puts on each ring of this start.
    TimerArmingNumber timer_arming_number_{};
    // Where the owning thread keeps the arming number of a ring of the timer waiting in its queue. It lives as long as the
    // thread, which made it when it created the timer.
    WaitingRingArmingNumber* waiting_ring_arming_number_{nullptr};

    // Connect payload fields

    /**
     * @brief The thread to notify.
     *
     * For Connect: the thread told ConnectionEstablished (carrying the assigned
     * ConnectionID) or ConnectionFailed (carrying a reason string) once the
     * non-blocking connect attempt completes.
     *
     * For RequestWritableNotification: the thread told ConnectionWritable. Left at
     * zero, it is the connection's owner; a thread pacing its sends on a connection
     * another thread owns names itself here.
     */
    ThreadID requesting_thread_id_{};

    /**
     * @brief The service to connect to, as a stable id from the ServiceRegistry.
     *
     * connect_to_service resolves the caller's service name to this id on the
     * application thread (failing fast if the name is unknown), so no std::string
     * rides the control-command queue. The reactor maps the id back to the
     * service's name and endpoints via the ServiceRegistry it was constructed with.
     */
    ServiceID service_id_{};

    // Disconnect / CloseAndReconnect / SendPdu / SendRaw / CommitRawBytes payload fields

    /**
     * @brief Identifies the target connection.
     *
     * Used by Disconnect, SendPdu, SendRaw, and CommitRawBytes commands. Must
     * be a valid ConnectionID previously delivered via a ConnectionEstablished
     * event.
     */
    ConnectionID connection_id_{};

    /**
     * @brief For LimitMessagesWaiting: the count of the connection's messages waiting in its thread's queue, shared
     *        by the thread, which made it, and the reactor, which keeps it for as long as the connection lasts
     *        (docs/framework/bounding_messages_waiting.md). Empty for every other command.
     */
    std::shared_ptr<MessagesWaitingLimit> messages_waiting_limit_;

    // SendPdu payload fields

    /**
     * @brief Pointer to the ExpandableSlabAllocator that owns the PDU or raw chunk.
     *
     * Each ApplicationThread owns its own outbound ExpandableSlabAllocator.
     * When enqueuing a SendPdu or SendRaw command the thread sets this field to
     * a pointer to its own allocator. The reactor calls
     * allocator_->deallocate(slab_id_, chunk_ptr) after the frame has been fully
     * transmitted.
     *
     * This pointer is never sent over the network -- it is purely local
     * bookkeeping so the reactor knows which allocator to return the chunk to.
     * ExpandableSlabAllocator::deallocate() is thread-safe so the reactor
     * may call it from the reactor thread without synchronisation.
     *
     * Must not be nullptr when the SendPdu or SendRaw command is processed.
     */
    ExpandableSlabAllocator* allocator_{nullptr};

    /**
     * @brief Slab ID of the chunk holding the outbound frame.
     *
     * Passed to allocator_->deallocate() alongside the chunk pointer after
     * the frame has been fully transmitted.
     */
    SlabHandle slab_id_{invalid_slab_handle};

    /**
     * @brief Pointer to the start of the PDU frame in the slab chunk.
     *
     * Points to the PduHeader, which is immediately followed by the encoded
     * payload. The reactor must not modify or free this memory until
     * transmission is complete.
     */
    void* pdu_chunk_ptr_{nullptr};

    /**
     * @brief Size of the PDU payload in bytes, excluding the PduHeader.
     *
     * The total frame size transmitted on the wire is
     * sizeof(PduHeader) + pdu_byte_count_.
     */
    uint32_t pdu_byte_count_{0};

    // SendRaw payload fields

    /**
     * @brief Pointer to the start of the raw outbound bytes in the slab chunk.
     *
     * The chunk contains the complete wire bytes exactly as they should be
     * transmitted -- no header is prepended by the reactor. The total number
     * of bytes transmitted is raw_byte_count_.
     *
     * The same allocator_ and slab_id_ fields used by SendPdu are reused for
     * slab ownership bookkeeping. The reactor calls
     * allocator_->deallocate(slab_id_, raw_chunk_ptr_) after transmission
     * completes.
     *
     * Must not be nullptr when the SendRaw command is processed.
     */
    void* raw_chunk_ptr_{nullptr};

    /**
     * @brief Total number of raw bytes to transmit.
     *
     * Unlike pdu_byte_count_, this is the complete wire size -- no header
     * arithmetic is applied.
     */
    uint32_t raw_byte_count_{0};

    // CommitRawBytes payload fields

    /**
     * @brief Number of bytes the application has finished processing.
     *
     * The reactor calls RawBytesProtocolHandler::commit_bytes(bytes_consumed_)
     * which advances the MirroredBuffer tail by this amount, freeing space for
     * future reads. Must be > 0 and <= MirroredBuffer::bytes_available() at the
     * time the command is processed.
     */
    int64_t bytes_consumed_{0};
    // NOLINTEND(cppcoreguidelines-non-private-member-variables-in-classes,misc-non-private-member-variables-in-classes)

  private:
    CommandTag tag_{CreateTimer};
};

inline bool operator==(const ReactorControlCommand& lhs, const ReactorControlCommand& rhs) {
    return lhs.is_equal(rhs);
}

inline bool operator!=(const ReactorControlCommand& lhs, const ReactorControlCommand& rhs) {
    return !lhs.is_equal(rhs);
}

} // namespaces
