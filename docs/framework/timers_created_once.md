# Timers created once, started and stopped many times {#timers_created_once}

**Status: proposed, for Andrew's review.** The design for [BUG-0128](../bug_list.md#bug_0128). The four decisions it
builds on were agreed with Andrew on 11 October 2026, and are in that entry; this document says how they are built.
Nothing in it is built. The questions for Andrew are in section 8.

## 1. The problem

`ApplicationThread` offers `start_one_off_timer`, `start_recurring_timer`, `start_recurring_timer_checked_between_messages`
and `cancel_timer`, and no way to create a timer separately from starting it. Every start creates a timer and every
cancel destroys one:

- **Starting** takes `Reactor::timer_registry_mutex_` on the application thread to hand out a timer number, and then, on
  the reactor thread, takes the same mutex again, allocates a `TimerHandler` from the heap, and calls `timerfd_create`,
  `timerfd_settime` and `epoll_ctl`.
- **Cancelling**, on the reactor thread, takes the mutex, calls `epoll_ctl` and `close`, frees the handler, and logs a
  line at Info.

The reactor thread carries every order, so each of these puts a lock, a heap allocation and three or four system calls
on the path every order takes, against principles F2 (no locks on fast paths) and F5 (no heap allocation there). It
happens during the trading day, because the gateways and the matching engine start and cancel timers for sessions as
they come and go: the FIX gateway's logon, authentication and sequence-state timeouts and its resend request retries,
both gateways' cancel-on-disconnect grace periods and cancel batches, the binary gateway's authentication timeout, and
the matching engine's reconciliation timer. 46 calls in the applications start or cancel timers.

## 2. The design in one paragraph

A thread creates every timer it will use while it initialises, unarmed. During the day it only starts and stops them,
which re-arms or disarms the timer the reactor already has: no lock, no allocation, no new descriptor. A ring left over
from an earlier start is recognised and dropped before the application sees it. Timers that belong to sessions, which
come and go during the day, are not each a timer: each thread that needs them keeps its own table of session deadlines
and checks it on one recurring timer created at start-up.

## 3. Creating a timer

`TimerID create_timer(TimerType type)` on `ApplicationThread`, callable only while the thread initialises, in
`on_initial_event` or before it. It hands out the timer number and puts an "add timer" command on the reactor's queue;
the reactor creates the timer's descriptor unarmed, registers it with epoll, and records it. Locks, allocation and
system calls are acceptable here, because this is start-up. Calling it once the thread is operational throws a
precondition exception, so a timer created during the day is found by the first test that does it.

Timer numbers are handed out by the thread that creates them, from a range of its own, so that handing them out needs
no lock either; the reactor records each one when its "add timer" command arrives.

## 4. Starting and stopping a timer

- `start_timer(TimerID id, std::chrono::microseconds interval)` puts a command on the reactor's queue, and the reactor
  calls `timerfd_settime` on the descriptor it already has. Starting a timer that is running re-arms it from now.
- `stop_timer(TimerID id)` puts a command on the queue, and the reactor disarms the descriptor. Stopping a timer that is
  not running does nothing.
- The timer's type, one-off or recurring, was fixed when it was created.
- Timers are destroyed only when the thread shuts down.

Neither takes a lock, allocates, or makes a system call on the application thread. On the reactor thread each makes one
system call, `timerfd_settime`, which today's start already makes among its four.

## 5. A ring from an earlier start

A timer can ring just before it is stopped or restarted, leaving its ring message in the application thread's queue. The
application would then act on a ring for a start it has since replaced: a logon timeout firing after the logon arrived,
for example.

Each timer keeps a count of its starts, on the application thread, raised by every `start_timer` and `stop_timer`. The
start command carries the count to the reactor, which puts it on each ring message (`EventMessage::create_timer_event`
gains the count). When the ring reaches the application thread, the framework compares its count with the timer's, and
drops a ring whose count is out of date before `on_timer_event` is called. The count is an integer kept with the timer,
so the comparison costs nothing measurable.

## 6. Timers that belong to sessions

Sessions arrive and leave during the day, so their timers cannot all be created at start-up. Instead each thread that
needs them creates one recurring timer at start-up, ticking every 10 milliseconds, and keeps its own table of session
deadlines: for each session, the time each of its deadlines falls due. On each tick it handles the deadlines that have
passed. Session deadlines are counted in seconds, so a tick of 10 milliseconds is precise enough, and per-session timing
sends no commands to the reactor at all.

The table holds at most one entry for each deadline of each session the thread can hold, sized from the most sessions
the thread accepts, which every gateway already has in its configuration (`[members] most_connected`), and allocated at
start-up. Finding the deadlines that have passed is a look across the table, at most a few thousand entries, every 10
milliseconds; a table ordered by deadline would make it cheaper, and is not needed for a few thousand sessions.

With timer numbers handed out by their threads (section 3) and the reactor's tables changed only by the reactor thread
during the day, `timer_registry_mutex_` has nothing left to protect, and is removed.

## 7. The change, and how it is shown

**In order:**

1. The framework: `create_timer`, `start_timer`, `stop_timer` and the count on a ring, beside the functions there are
   now, with unit tests: a timer created during initialisation and started and stopped many times rings as started; a
   ring from an earlier start is dropped; creating a timer once operational throws; and a heap-use test, as
   `EngineReportSendingHeapUseTest` does, counting no allocation in a million starts and stops.
2. Each application in turn, from the old functions to the new: the recurring timers made at start-up become created
   and started; the session timers move to the thread's table of deadlines.
3. The old functions and `timer_registry_mutex_` are removed, once nothing calls them.

**Shown by:** the unit tests above; every HA scenario, in both orders of starting; the fairness and soak tests a change
to the reactor needs, since timers share its loop with every connection: a trading-day latency run compared with the
last, and a soak of a day's length at a steady rate with sessions logging on and off throughout, checking that no
descriptor or memory grows.

## 8. Questions for Andrew

1. Is a tick of 10 milliseconds right for the session deadlines, or should each thread choose its own?
2. Are the new functions added beside the old ones and the applications moved one at a time, as proposed, rather than
   the old functions changed in place?
3. Is a look across the table of deadlines on each tick acceptable for a few thousand sessions, rather than a table
   ordered by deadline?
