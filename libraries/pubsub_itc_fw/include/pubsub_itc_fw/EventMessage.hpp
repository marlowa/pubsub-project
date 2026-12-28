#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>
#include <string>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventType.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/TimerArmingNumber.hpp>
#include <pubsub_itc_fw/TimerID.hpp>

namespace pubsub_itc_fw {

class MirroredBuffer;

/** @ingroup messaging_subsystem */

/**
 * @brief A unified, low-latency message envelope for inter-thread and reactor events.
 *
 * This class is designed as a lightweight, non-owning wrapper around event data.
 * It uses raw pointers for its payload to avoid heap allocations and overhead
 * in the critical path. All messages are created via static factory methods to
 * ensure consistent state and initialisation.
 *
 * Payload ownership:
 *   For system event messages such as INIT or TERM the payload pointer is nullptr.
 *
 *   For FrameworkPdu messages, the payload points into a slab chunk allocated by
 *   the reactor's inbound slab allocator. The slab_id() accessor returns the
 *   corresponding slab ID. The receiving ApplicationThread must call
 *   release_pdu_payload() (or deallocate directly) after processing the payload.
 *   Failure to do so leaks the slab chunk.
 *
 *   For PubSubCommunication messages the payload is a borrowed zero-copy view. It
 *   points into the slab chunk of the FrameworkPdu (a TopicPage) being decoded, and
 *   the record metadata into that page's decode arena; it is valid only for the
 *   duration of the on_pubsub_message() call. The receiver must not free it -- the
 *   framework owns the slab and releases it once the page is fully delivered -- and
 *   must copy anything it needs beyond the call, since the arena is reused on the
 *   next inbound event.
 *
 *   For InterthreadCommunication messages with a non-null payload, the buffer is
 *   managed by the receiving component's allocator and the receiving thread frees it.
 *
 * Type safety:
 *   This class relies on explicit type checking and casting. The get_as()
 *   method is highly unsafe and must only be used after verifying the message
 *   type.
 */
class EventMessage {
  public:
    /**
     * @brief Header structure containing message metadata.
     */
    struct Header {
        EventType type;
        int payload_size;
        int64_t tail_position;                 ///< Used for RawSocketCommunication events.
        TimerID timer_id;                      ///< Used for Timer events.
        TimerArmingNumber timer_arming_number; ///< Used for Timer events: the start the ring belongs to (TimerHandler::arm).
        std::string reason;                    ///< Used for Termination and ConnectionFailed/ConnectionLost events.
        ThreadID originating_thread_id;        ///< Used for InterthreadCommunication events.
        ConnectionID connection_id;            ///< Used for ConnectionEstablished and ConnectionLost events.
    };

  private:
    Header header_;
    const uint8_t* payload_{nullptr};
    // For an InterthreadCommunication message made by carry() (WalFollowing.hpp): the function that destroys the heap
    // object its payload points at, used only when the message is dropped without being delivered
    // (free_carried_object()). The receiver of a delivered message takes the object with take_carried() and this is
    // not used. nullptr for every other message.
    void (*carried_object_destroyer_)(const uint8_t* object){nullptr};
    int16_t pdu_id_{-1};
    // Whether the reactor counted this FrameworkPdu message against its connection's limit on the messages waiting
    // (docs/framework/bounding_messages_waiting.md). Messages queued before the limit took effect were not counted, and
    // must not be counted as taken.
    bool counted_for_messages_waiting_{false};
    int64_t seq_no_{0};
    // Monotonic nanoseconds at the moment this message was handed to a thread's queue.
    // Written by ApplicationThread::enqueue and read once in process_message, so the
    // difference is time spent queued plus the wakeup -- not time spent building the
    // message, which happens before the stamp. Zero means never enqueued, which is how
    // a message that reached process_message by some other route is told apart from one
    // that arrived instantly; such a message is counted as unstamped rather than
    // recorded as though it had waited since the epoch.
    int64_t enqueued_ns_{0};
    SlabHandle slab_id_{invalid_slab_handle}; ///< Owning slab for FrameworkPdu messages; invalid_slab_handle when not slab-allocated.
    // Keeps the MirroredBuffer alive for RawSocketCommunication events so that
    // payload_ remains a valid pointer even if the originating connection's
    // handler has been destroyed. Empty (nullptr) for every other event type.
    std::shared_ptr<MirroredBuffer> raw_buffer_owner_;

    /**
     * @brief Private constructor for events with a payload.
     * @param[in] type         The type of the event.
     * @param[in] payload_data The raw pointer to the payload data.
     * @param[in] size         The size of the payload in bytes.
     */
    EventMessage(EventType type, const uint8_t* payload_data, int size)
        : header_{type, size, 0, TimerID(), TimerArmingNumber(), "", ThreadID(), ConnectionID()}, payload_(payload_data) {}

  public:
    // Disallow copy, allow move.
    EventMessage(const EventMessage&) = delete;
    EventMessage& operator=(const EventMessage&) = delete;
    EventMessage(EventMessage&& other) = default;
    EventMessage& operator=(EventMessage&& other) = default;

    /**
     * @brief Frees the heap object this message carries, if it carries one, for a message that is being dropped
     *        without being delivered.
     *
     * A message made by create_carrying_message() points at an object its sender made on the heap and gave up, for
     * the receiver to take with take_carried(). A message that never reaches its receiver would lose the object:
     * Reactor::route_message drops a message for a thread that is unknown, not running or shutting down, and a queue
     * drops the messages it holds when it is destroyed and those it is given while shutting down. Each of those calls
     * this. It must not be called for a message that has been delivered, whose object belongs to the receiver.
     *
     * Does nothing for a message that carries no object. Clears the record of the object, so that calling it a second
     * time does nothing.
     */
    void free_carried_object();

    /// Marks a FrameworkPdu message as counted against its connection's limit on the messages waiting. Reactor thread.
    void mark_counted_for_messages_waiting() {
        counted_for_messages_waiting_ = true;
    }

    /// Whether the reactor counted this message against its connection's limit on the messages waiting.
    [[nodiscard]] bool counted_for_messages_waiting() const {
        return counted_for_messages_waiting_;
    }

    /**
     * @brief Gets the PDU message identifier.
     *
     * Meaningful for EventType::FrameworkPdu and EventType::PubSubCommunication. Identifies
     * the specific PDU type as defined by the DSL-generated message ID constants.
     * The ApplicationThread uses this value to select the correct decode function
     * for the incoming PDU payload.
     *
     * @return The PDU identifier as a signed 16-bit integer.
     */
    [[nodiscard]] int16_t pdu_id() const {
        return pdu_id_;
    }

    /** @brief Monotonic nanoseconds when this message was enqueued; 0 if it never was. */
    [[nodiscard]] int64_t enqueued_ns() const {
        return enqueued_ns_;
    }

    /** @brief Stamp the enqueue time. Called by ApplicationThread immediately before the hand-off. */
    void set_enqueued_ns(int64_t value) {
        enqueued_ns_ = value;
    }

    /**
     * @brief Gets the sequencer-assigned sequence number.
     *
     * Meaningful for EventType::FrameworkPdu and EventType::PubSubCommunication.
     * Carries the monotonic sequence number stamped by the sequencer when the PDU
     * was forwarded to downstream consumers. Returns 0 for PDUs that have not yet
     * been stamped (e.g. inbound order PDUs received by the sequencer itself
     * from a gateway).
     *
     * @return The sequence number as a signed 64-bit integer.
     */
    [[nodiscard]] int64_t seq_no() const {
        return seq_no_;
    }

    /**
     * @brief Factory method for reactor internal events (Initial, AppReady).
     * @param[in] type Event type.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_reactor_event(EventType type);

    /**
     * @brief Factory method for timer events.
     * @param[in] timer_id    The ID of the timer that rang.
     * @param[in] arming_number The number the owning thread gave the start that armed the timer, by which the thread
     *                          drops a ring left over from an earlier start.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_timer_event(TimerID timer_id, TimerArmingNumber arming_number);

    /**
     * @brief Factory method for termination events.
     * @param[in] reason Termination reason string.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_termination_event(const std::string& reason);

    /**
     * @brief Factory method for a pub/sub topic record delivered to on_pubsub_message().
     *
     * The payload is a borrowed zero-copy view valid only for the duration of the
     * on_pubsub_message() call (see the payload-ownership note above). seq_no and
     * pdu_id carry the record's sequencer sequence number and DSL message id.
     *
     * @param[in] data   Borrowed pointer to the record payload bytes.
     * @param[in] size   Size of the payload in bytes.
     * @param[in] pdu_id DSL message id of the record (e.g. NewOrderSingle).
     * @param[in] seq_no Sequencer-assigned sequence number of the record.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_pubsub_message(const uint8_t* data, int size, int16_t pdu_id, int64_t seq_no);

    /**
     * @brief Factory method for inter-thread communication messages.
     * @param[in] originating_thread_id The ID of the thread that created the message.
     * @param[in] data                  Raw pointer to the serialised object data.
     * @param[in] size                  Size of the data in bytes.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_itc_message(ThreadID originating_thread_id, const uint8_t* data, int size);

    /**
     * @brief Factory method for an inter-thread message that carries a heap object to its receiver (carry()).
     *
     * As create_itc_message(), with the function that destroys the object, so that a message dropped before it is
     * delivered frees what it carries (free_carried_object()).
     *
     * @param[in] originating_thread_id The ID of the thread that created the message.
     * @param[in] object                The object, which the sender made on the heap and gives up.
     * @param[in] size                  The size of the object in bytes.
     * @param[in] destroyer             Destroys the object; it must be the deletion that matches how it was made.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_carrying_message(ThreadID originating_thread_id, const uint8_t* object, int size,
                                                              void (*destroyer)(const uint8_t* object));

    /**
     * @brief Factory method for raw socket data (e.g. for foreign protocols).
     *
     * The tail_position parameter records the MirroredBuffer tail at the moment
     * of enqueue. The receiving ApplicationThread compares this against its last
     * seen tail to detect unambiguously whether the tail advanced between
     * deliveries, without relying on the fragile available < last_available_
     * heuristic.
     *
     * The buffer_owner parameter extends the lifetime of the MirroredBuffer
     * beyond the lifetime of its owning RawBytesProtocolHandler. Each event
     * holds a shared_ptr to the buffer it points into; the buffer is only
     * destroyed once the handler AND every event that references it have all
     * been destroyed. This prevents a dangling-pointer crash that would
     * otherwise occur when the reactor tears down a connection (and its
     * handler/buffer) while events for that connection are still in the
     * application thread's queue.
     *
     * @param[in] connection_id  The connection on which the data was received.
     * @param[in] data           Raw pointer to the socket data.
     * @param[in] size           Size of the data in bytes.
     * @param[in] tail_position  MirroredBuffer tail at enqueue time.
     * @param[in] buffer_owner   Shared owner of the MirroredBuffer that `data`
     *                           points into. Must not be nullptr.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_raw_socket_message(const ConnectionID& connection_id, const uint8_t* data, int size, int64_t tail_position,
                                                                std::shared_ptr<MirroredBuffer> buffer_owner);

    /**
     * @brief Factory method for framework PDU messages.
     *
     * These messages represent fully packetised PDUs decoded by the reactor's
     * framing layer. The payload is a slab-allocated chunk containing the raw
     * PDU bytes after header removal. The caller must pass the slab_id returned
     * by ExpandableSlabAllocator::allocate() so the receiving thread can free
     * the chunk after processing.
     *
     * @param[in] data           Pointer to the slab-allocated PDU payload. Must not be nullptr.
     * @param[in] size           Size of the PDU payload in bytes.
     * @param[in] slab_id        Slab ID from ExpandableSlabAllocator::allocate().
     * @param[in] connection_id  ConnectionID identifying the source connection.
     * @param[in] pdu_id         DSL message ID, taken from the inbound PduHeader.
     * @param[in] seq_no         Sequencer-assigned sequence number from the inbound PduHeader,
     *                           or 0 if the PDU has not yet been stamped by the sequencer.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_framework_pdu_message(const uint8_t* data, int size, SlabHandle slab_id, const ConnectionID& connection_id,
                                                                   int16_t pdu_id, int64_t seq_no);

    /**
     * @brief Factory method for a successful outbound connection event.
     *
     * Delivered to the ApplicationThread that requested the connection when the
     * reactor has fully established the TCP connection and assigned a ConnectionID.
     *
     * @param[in] connection_id The ConnectionID assigned by the reactor.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_connection_established_event(const ConnectionID& connection_id);

    /**
     * @brief Factory method for a failed outbound connection attempt.
     *
     * Delivered to the ApplicationThread that requested the connection when the
     * TCP connect attempt fails (e.g. connection refused, timeout).
     *
     * @param[in] reason Human-readable description of the failure.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_connection_failed_event(const std::string& reason);

    /**
     * @brief Factory method for an unexpected connection loss event.
     *
     * Delivered to the ApplicationThread associated with a connection when the
     * reactor detects that the TCP connection has been dropped.
     *
     * @param[in] connection_id The ConnectionID of the lost connection.
     * @param[in] reason        Human-readable description of why the connection was lost.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_connection_lost_event(const ConnectionID& connection_id, const std::string& reason);

    /**
     * @brief Factory method for a connection-writable event.
     *
     * Delivered to the ApplicationThread that called request_writable_notification()
     * for a connection, once that connection can accept another outbound frame. Lets
     * an application pace its own sends (e.g. streaming records from a WAL) instead of
     * queueing everything at once.
     *
     * @param[in] connection_id The ConnectionID that can accept another frame.
     * @return EventMessage instance.
     */
    [[nodiscard]] static EventMessage create_connection_writable_event(const ConnectionID& connection_id);

    /**
     * @brief Gets the MirroredBuffer tail position at enqueue time.
     *
     * Valid only for RawSocketCommunication events. The ApplicationThread
     * uses this to detect unambiguously whether the tail advanced between
     * two deliveries.
     *
     * @return Tail position in bytes at the time the message was enqueued.
     */
    [[nodiscard]] int64_t tail_position() const;

    /**
     * @brief Gets the event type.
     * @return The event type.
     */
    [[nodiscard]] EventType type() const;

    /**
     * @brief Gets the payload size in bytes.
     * @return The size of the payload, or 0 if no payload.
     */
    [[nodiscard]] int payload_size() const;

    /**
     * @brief Gets the timer ID.
     *
     * Valid only for Timer events.
     * @return The timer ID.
     */
    [[nodiscard]] TimerID timer_id() const;

    /**
     * @brief The number the owning thread gave the start that armed the timer that rang.
     *
     * Valid only for Timer events.
     */
    [[nodiscard]] TimerArmingNumber timer_arming_number() const;

    /**
     * @brief Gets the reason string.
     *
     * Valid for Termination, ConnectionFailed, and ConnectionLost events.
     * @return A const reference to the reason string.
     */
    [[nodiscard]] const std::string& reason() const;

    /**
     * @brief Gets the ID of the thread that sent the message.
     *
     * Valid only for InterthreadCommunication events.
     * @return The originating thread ID.
     */
    [[nodiscard]] ThreadID originating_thread_id() const;

    /**
     * @brief Gets the connection ID.
     *
     * Valid for ConnectionEstablished and ConnectionLost events.
     * @return The ConnectionID.
     */
    [[nodiscard]] const ConnectionID& connection_id() const;

    /**
     * @brief Gets the slab ID for FrameworkPdu messages.
     *
     * Valid only for FrameworkPdu events. Returns -1 for all other event types.
     * The receiving ApplicationThread must pass this value to
     * ExpandableSlabAllocator::deallocate() along with payload() after processing.
     *
     * @return The slab ID, or -1 if not a slab-allocated payload.
     */
    [[nodiscard]] SlabHandle slab_id() const;

    /**
     * @brief Gets read-only access to the payload data.
     *
     * @warning Returns a raw pointer. The caller must not attempt to free
     * or modify the memory.
     * @return A const pointer to the payload bytes, or nullptr if no payload.
     */
    [[nodiscard]] const uint8_t* payload() const;

    /**
     * @brief Casts the payload to the specified type.
     *
     * @warning Extremely unsafe. Performs a reinterpret_cast and relies
     * entirely on the caller to ensure the underlying data is of type T.
     * Must only be used in performance-critical code after type() has been
     * checked.
     *
     * @tparam T The type to cast the payload to.
     * @return A const reference to the payload cast as type T.
     */
    template <typename T> [[nodiscard]] const T& get_as() const {
        return *reinterpret_cast<const T*>(payload_);
    }
};

/**
 * @brief What a LockFreeMessageQueue of EventMessage does with a message it drops without it being taken: frees the
 *        object the message carries, if it carries one (EventMessage::free_carried_object()).
 *
 * Declared here, beside EventMessage, so that every file that uses such a queue sees it, and found by the queue by
 * argument-dependent lookup; the queue's own version, for any other element, does nothing.
 *
 * @param[in,out] message The message being dropped.
 */
void discarded_by_queue(EventMessage& message);

} // namespaces
