
# Messages Between Threads

Every event an `ApplicationThread` receives arrives as an `EventMessage` on its
`LockFreeMessageQueue<EventMessage>`: messages from other threads, timers, inbound PDUs and raw
bytes, connection events, and the start-up and shutdown events. This document describes that
envelope, which event types it carries and who owns each payload, and how one thread sends a
message to another. The queue itself, and how the thread waits for work, are in
[Threading](threading.md).

---

## 1. EventMessage

`EventMessage` is a non-owning envelope: it carries metadata and a raw pointer to a payload,
never the payload itself. All messages are made by static factory methods
(`create_itc_message`, `create_timer_event`, `create_termination_event`,
`create_framework_pdu_message` and so on), so that each type is always constructed with the
fields it needs.

Its header holds:

- `EventType type` — which kind of event this is (see the table below)
- `int payload_size` — size in bytes of the payload, if there is one
- `int64_t tail_position` — for `RawSocketCommunication`
- `TimerID timer_id` — for `Timer`
- `std::string reason` — for `Termination`, `ConnectionFailed` and `ConnectionLost`
- `ThreadID originating_thread_id` — for `InterthreadCommunication`
- `ConnectionID connection_id` — for the connection events

and alongside the header:

- `const uint8_t* payload_` — the payload, or `nullptr`
- `SlabHandle slab_id_` — for `FrameworkPdu`, the handle of the inbound slab chunk holding the
  payload; `invalid_slab_handle` otherwise
- `int16_t pdu_id_` and `int64_t seq_no_` — for `PubSubCommunication`
- `std::shared_ptr<MirroredBuffer> raw_buffer_owner_` — for `RawSocketCommunication`, keeps the
  receive buffer alive while the message refers into it, even if the connection's handler has
  been destroyed; empty for every other type
- `int64_t enqueued_ns_` — the monotonic time at which the message was put on the receiving
  thread's queue, used for the queue-latency histogram
- `carried_object_destroyer_` — for an `InterthreadCommunication` message made by `carry()`, the
  function that destroys the object the payload points at; `nullptr` otherwise. See section 4

Because of the `std::string` and the `shared_ptr`, an `EventMessage` is not a small plain
structure, and it is moved, not copied, into the queue.

`get_as<T>()` reinterprets the payload pointer as a `const T&`. It checks nothing, so it must
only be used once the event type has been checked.

### Event types and who owns the payload

| `EventType` | Payload | Who frees it |
|---|---|---|
| `Initial`, `AppReady`, `Termination`, `Timer` | None | — |
| `InterthreadCommunication` | Whatever the sender points at, or nothing | A message made by `carry()` points at an object on the heap: the receiver takes it with `take_carried()`, and the framework frees it if the message is dropped (section 4). For any other message, agreed between sender and receiver; the framework does not free it |
| `FrameworkPdu` | A chunk of the reactor's inbound slab allocator | The receiving thread, by calling `release_pdu_payload(msg)` once it has finished. Not doing so leaks the chunk |
| `PubSubCommunication` | A view into the slab chunk of the page being delivered | The framework. The view is valid only during the `on_pubsub_message()` call, so the receiver copies anything it needs to keep |
| `RawSocketCommunication` | A view into the connection's `MirroredBuffer` | Released by the application telling the reactor how many bytes it has consumed (see [Socket Comms](socket_comms.md)) |
| `ConnectionEstablished`, `ConnectionFailed`, `ConnectionLost`, `ConnectionWritable` | None | — |

`ApplicationThread::process_message()` calls the matching `on_...` callback for each type; the
list of callbacks is in [Threading](threading.md#threading_callbacks).

---

## 2. Sending a Message to Another Thread

A thread sends a message to another with `post_message(target_thread_id, message)`, having
built it with `EventMessage::create_itc_message(originating_thread_id, data, size)`.

- If the target is the sending thread itself, the message goes straight onto its own queue.
- Otherwise `post_message()` calls `Reactor::route_message()`, which finds the target thread by
  its `ThreadID` and calls its `enqueue()`. `enqueue()` stamps `enqueued_ns_`, puts the
  message on the queue, and writes to the target's eventfd to wake it.

`route_message()` does not always deliver. It silently drops the message if the target
`ThreadID` is not registered, if the target is not running, if the target is shutting down or
has terminated, or if the originating thread is not registered or not running. It throws
`PubSubItcException` if the target is running but not yet `Operational`, and
`PreconditionAssertion` if any message other than the four events the reactor itself sends
(`Initial`, `AppReady`, `Timer` and `Termination`) is posted before the reactor has finished
initialising. Looking up the threads takes no lock: the reactor's table of threads changes only
before the reactor runs and after its threads have been joined.

A message can also be dropped after it is on the queue. A thread that is shutting down drops the
messages it still takes off its queue, a queue that has shut down refuses the messages it is
given, and a queue that is destroyed drops the messages it still holds. Section 4 says what
happens to a carried object in each case.

On the receiving side the message is delivered to the pure virtual `on_itc_message()`.

---

## 3. How the Venue Uses It

Most venue components implement `on_itc_message()` with an empty body: a component's
application thread exchanges its work with other processes as PDUs over TCP, and receives
everything else as reactor events. Three things use thread-to-thread messages, all by carrying
objects (section 4):

- The sequencer's thread and its WAL reading thread (`WalReadingThread`). The sequencer sends a
  `WalReadingCommand` asking for part of its WAL to be read; the WAL reading thread answers with
  `WalReadingReport`s, which the sequencer's `WalFollowerService` takes.
- The order activity recorder's thread (`RecorderThread`) and the thread that sends its records to
  the external messaging system. That thread tells the recorder how each record fared with a
  `ProducerReport`, sent by `ProducerReportSender`.
- The framework's own tests.

---

## 4. Carrying an Object to Another Thread

An `EventMessage` does not own its payload: it holds a pointer and a size. To send an object to
another thread, the sender makes it on the heap and gives it up to the message with
`carry(from, std::move(object))` (`WalFollowing.hpp`). The message points at the object, and the
receiver takes it back into a `std::unique_ptr` with `take_carried<T>(message)`, which checks that
the message is an `InterthreadCommunication` message of the right size whose payload begins with
the type's marker, and returns `nullptr` if it is not. A type that is carried this way has a
`static constexpr uint32_t marker` and a first member `uint32_t identity{marker};`.

Until the receiver takes it, the object belongs to the message. A message can be dropped before
it is delivered, in the places listed at the end of section 2, and the object would then be
lost. To prevent that, `carry()` makes the message with `EventMessage::create_carrying_message()`,
which also records the function that destroys a `T`. `EventMessage::free_carried_object()` calls
that function and forgets the object, so that a second call does nothing; for a message that
carries nothing it does nothing. It is called:

- by `Reactor::route_message()`, at each place it drops a message or throws instead of
  delivering it;
- by `ApplicationThread::process_message()`, for a message it drops because the thread is
  shutting down, or refuses because the thread is not yet operational;
- by `LockFreeMessageQueue`, for a message it is given after it has shut down, and for the
  messages it still holds when it is destroyed (and, in the build for Valgrind, those it holds
  when it shuts down). The queue calls `discarded_by_queue(element)` for each such element. Its
  own version does nothing; the version for `EventMessage`, declared beside it in
  `EventMessage.hpp` and found by argument-dependent lookup, calls `free_carried_object()`.

It is never called for a message that has been delivered: the receiver owns the object from
then on, and frees it by letting go of the pointer `take_carried()` gave it.

---

## See Also

- [Threading](threading.md) — the queue, the run loop, the lifecycle and the callbacks
- [Allocators](allocators.md) — the pools behind the queue nodes and the slabs behind PDU payloads
