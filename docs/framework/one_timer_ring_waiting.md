# At most one ring of a timer waits in its thread's queue {#one_timer_ring_waiting}

**Status: built.** The design that fixes [BUG-0360](../bug_list.md#bug_0360). The shape, one atomic value for each
timer that the reactor sets and the owning thread clears, was agreed with Andrew on 23 December 2026 and is in that
entry. This document says how it is built and why.

## 1. The problem it solves

A timer's descriptor rings on the reactor thread, and its handler runs on the application thread that owns it. When
the descriptor rings, the reactor reads from it the number of expirations since it last read it, and puts one timer
event in the owning thread's queue for all of them (`TimerHandler::handle_event`). That combines expirations only when
the reactor itself was too late to read the descriptor.

The usual way to fall behind is the other one: the application thread is busy, with a slow handler or with a flood of
data that it serves before its timers (`prioritise_data_over_timers`). The reactor is not held up by that, so it reads
the descriptor at every ring, finds one expiration each time, and puts one event in the queue for each ring. A timer of
1 millisecond adds a thousand events during a stall of a second, and when the thread catches up it runs the handler a
thousand times, back to back. That delays every message queued behind those events, and repeats work that was wanted
once, such as sending a heartbeat or taking a snapshot.

## 2. The design in one paragraph

Each timer has one atomic 32-bit number, kept by the owning thread beside its other facts about the timer. It holds
the arming number (`TimerArmingNumber`) of a ring of this timer that is waiting in the thread's queue, or zero when no
ring is waiting. When the descriptor rings, the reactor reads it as now, and then looks at the number: if it already
holds the arming number of the current start, a ring of this start is waiting, so the reactor sends nothing. Otherwise
it writes the current arming number and sends the ring. When the thread comes to handle a ring, it puts zero back,
but only if the number still holds that ring's own arming number, and it does that before it decides whether to run
the handler. So a busy thread has at most one ring of each start of each timer waiting for it, and when it gets to it,
it runs the handler once.

## 3. Why the number holds an arming number, not just "a ring is waiting"

A flag that said only "a ring is waiting" would lose a ring. A one-off timer that is started, rings, and is started
again before the thread has taken the first ring would have its flag set by the first ring. The ring of the second
start would then find the flag set and be dropped by the reactor, and the first ring, from an earlier start, would be
dropped by the thread (`timers_created_once.md`, section 6, "A ring from an earlier start"). The timer would never run
for its second start. `TimerTest.AOneOffTimerStartedAgainWhileItsEarlierRingWaitsRingsForTheNewStart` does exactly
this, and fails with such a flag.

With the arming number in its place, a ring of a new start is never held back by a ring of an earlier one: the reactor
sends it, and writes the new start's number over the old one. When the thread takes the old ring, the number no longer
holds that ring's arming number, so the thread leaves it alone; the ring of the new start clears it when it is taken.
Only rings of the same start are combined, and they are the ones that mean the same thing.

Zero cannot be confused with a start, because no start is given the arming number zero (`next_arming_number`). The
arming number moves on by one at every start and every stop, so two starts share a number only four thousand million
starts apart, and a ring would have to wait in the queue that long for them to be confused.

## 4. Why no ring is lost

A ring the reactor does not send must be followed by a run of the handler that begins after the ring, or the
application would miss the time passing. The reactor holds a ring back only when the number holds the current start's
arming number, which means a ring of this start was sent and the thread has not yet started to handle it. The thread
puts zero back before it runs the handler, so the handler run that ring leads to begins after the zero was put back,
and so after any ring the reactor held back while the number was set.

Two orderings make that true.

1. **The reactor writes the number before it puts the ring in the queue.** If it wrote it after, the thread could take
   the ring and find nothing to clear, and the reactor would then set the number with no ring waiting, and hold back
   every later ring of that start for ever.
2. **The thread clears the number before it runs the handler,** and before it drops a ring from an earlier start, so
   that the number is cleared whatever happens to the ring.

Only the reactor thread writes an arming number into it, and only the owning thread writes zero, with a
compare-and-swap that expects the ring's own arming number. The reactor's read and its write are not one atomic step,
and need not be: between them, the thread can only change the number from a nonzero value to zero, and the reactor's
write then puts a ring in the queue to match it.

## 5. What it costs, and what it does not do

On the reactor thread, an atomic load and an atomic store for each ring; on the application thread, one
compare-and-swap for each ring it takes. No lock, no allocation and no system call. The number is allocated when the
timer is created, which happens while the thread initialises (`timers_created_once.md`), and the reactor is given its
address with the command that creates the timer's descriptor, so neither thread looks into the other's tables.

The reactor still reads the descriptor at every ring, even when it sends nothing, because epoll would otherwise go on
reporting the descriptor ready.

It does not change the timers that are also checked between messages
(`create_recurring_timer_checked_between_messages`). They run from the clock, before each message, as before, and a ring
of theirs that arrives in the queue soon after such a run is still dropped. The number only stops their rings from
piling up behind a flood of messages.

A ring that arrives while the thread is shutting down, or after the reactor has stopped, is dropped as before and
does not set the number.

## 6. How it is checked

The tests, in `TimerTest.cpp`, each with a real reactor and a real application thread:

- `SlowHandlerCoalescesExpirations`: a recurring timer of 2 milliseconds whose handler takes 100 milliseconds the first
  time it runs, so that about fifty rings come while it runs. Within 10 milliseconds of the slow run's end the handler
  runs at least once, so the rings were not lost, and at most ten times, where it ran 55 times when every ring was
  queued.
- `ARingThatCameDuringASlowRunRunsTheHandlerAgainAsSoonAsItReturns`: a recurring timer of 20 milliseconds whose
  handler takes 110 milliseconds the first time. The handler runs again within 5 milliseconds of that run's end,
  because a ring waited. This is what fails if the thread clears the number after the handler instead of before it:
  the handler then runs again only at the timer's next ring, 9.9 milliseconds later.
- `AThreadServingDataFirstRunsItsTimerOnceAfterAFlood`: a thread that serves data before timers, given 600 messages
  of a millisecond each, some thirty intervals of its 20 millisecond timer. Within half an interval of the last
  message, the timer's handler runs once or twice, where it ran 30 times when every ring was queued.
- `EachOfABusyThreadsTimersRunsOnceAfterAFloodWhateverItsInterval`: the same flood, with three timers of 1, 5 and 20
  milliseconds. Each runs once or twice in the half millisecond after the flood, where they ran 600, 120 and 30 times
  when every ring was queued, and where none ran when all three shared one number.
- `AOneOffTimerStartedAgainWhileItsEarlierRingWaitsRingsForTheNewStart`: section 3.
- The tests of a ring from an earlier start, of one-off timers started again from their own handler, of timers
  checked between messages, and of tables of deadlines, all as before.

Each of the following faults was put into the code in turn, and the timer tests were run three times with each. Every
fault was caught in every run, by the tests named above: the reactor sending every ring; a flag that says only
"a ring is waiting"; one number for every timer; the thread never clearing the number, which also stops seven of the
other timer tests; and the thread clearing it after the handler. The reactor writing the number after it queues the
ring is not caught by a test: it goes wrong only if the thread takes the ring in the moment between the two, which no
test can arrange. It is written in the order section 4 requires, and says why where it is done.

The whole of the framework's unit and integration tests pass, the integration tests three times over, among them the
soak of 100,000 sends driven by a recurring timer of one millisecond and the tests of the reactor's fairness to five
clients sending at once (`PduBurstIntegrationTest.cpp`).

The venue's high availability suite, with the primary matching engine first, passes 161 of its 163 scenarios with the
change built in. Scenarios 10 and 132 each failed once in it, and each passed in five runs on its own afterwards. No way
has been found for the change to cause either failure; both are recorded, as [BUG-0378](../bug_list.md#bug_0378) and
[BUG-0379](../bug_list.md#bug_0379).
