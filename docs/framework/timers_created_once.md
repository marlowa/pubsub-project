# Timers created once, started and stopped many times {#timers_created_once}

**Status: built.** The design that fixes [BUG-0128](../bug_list.md#bug_0128). The four decisions it builds on were
agreed with Andrew on 11 October 2026 and are in that entry; this document says how they are built and why. The
decisions taken in building it are in section 9.

## 1. The problem it solves

The reactor thread carries every order. Anything it does when a timer is started or stopped costs orders time. If
every start of a timer created one, and every stop destroyed one, each start would take a lock, allocate a handler from
the heap, and make the system calls that create a timer descriptor, set it and register it with epoll, and each stop
would take the lock again, remove the descriptor from epoll, close it and free the handler. That is against
principles F2 (no locks on fast paths) and F5 (no heap allocation there), and it would happen during the trading day,
because the gateways and the matching engine time things for sessions as they come and go: logon, authentication and
sequence-state timeouts, resend request retries, cancel-on-disconnect grace periods, and the matching engine's
reconciliation.

## 2. The design in one paragraph

A thread creates every timer it will use while it initialises, unarmed. During the day it only starts and stops them,
which arms or disarms the timer the reactor already has: no lock, no allocation, no new descriptor. A ring left over
from an earlier start is recognised and dropped before the application sees it. Deadlines that belong to sessions,
which come and go during the day, are not each a timer: each thread that needs them keeps a table of session deadlines
and checks it on one recurring timer created at start-up.

## 3. Why creating a timer and starting it are separate

It would be simpler for a thread to ask for a timer at the moment it wants one, and for the timer to go away when it is
cancelled or has rung. Creating and starting are separate for these reasons.

1. **Creating a timer is expensive, and starting one is cheap.** Creating a timer makes a descriptor
   (`timerfd_create`), registers it with epoll (`epoll_ctl`), allocates a `TimerHandler` from the heap and records it in
   the reactor's table of timers. Destroying it undoes all four. Starting a timer that already exists is one call to
   `timerfd_settime`, and stopping it is another. All of this happens on the reactor thread, which carries every order.
   If every start created a timer, a lock, a heap allocation and several system calls would sit on the path every order
   takes, against principles F2 (no locks on fast paths) and F5 (no heap allocation there), at exactly the times the
   venue is busiest: when members log on and off and sessions come and go. Created once at start-up, those costs are
   paid while nothing is trading.

2. **Closing a descriptor during the day can close someone else's file.** When a descriptor is closed, Linux gives
   its number to the next file any thread of the process opens. A timer destroyed during the day therefore leaves a
   number that another thread may be using a moment later, and any mistake that closes the timer's number a second
   time closes that other thread's file instead, which is what BUG-0295 was. A timer that is created once and closed
   only at shutdown cannot do this while the venue is trading.

3. **No lock is needed anywhere.** A thread hands out the numbers of its own timers from a range of numbers that is its
   own (`timers_in_a_block` in `TimerID.hpp`), so no two threads can hand out the same number and they share no counter.
   The reactor's table of timers changes only on the reactor thread. The thread's own record of its timers is fixed
   once it is operational, so nothing it holds can be moved or freed under it.

4. **A timer keeps one number for the whole day.** The thread can then hold the number in a member, compare a ring
   with it, and ask `timer_is_running` whether it is running, instead of keeping a flag of its own beside it that can
   fall out of step with the timer. It also means a ring left over from an earlier start of the same timer has to be
   recognised, which is what the arming number in section 6 does.

5. **Resources do not grow with activity.** The number of descriptors and the memory the timers use are fixed when the
   threads have initialised. A day with many logons uses no more of either than a quiet day, so neither can run out
   during the day, and a soak test can check that neither grows.

6. **A mistake is found at once.** Because a timer can be created only while the thread initialises, a thread that
   tries to create one during the day is refused with a precondition exception the first time any test runs that code,
   rather than working correctly and quietly costing time on the order path.

Timers that belong to sessions are the case that does not fit: sessions come and go, so their timers cannot be created
at start-up. Section 7 says how they are handled instead, without creating timers during the day.

## 4. Creating a timer

`TimerID create_timer(TimerType type)` on `ApplicationThread`, and `create_recurring_timer_checked_between_messages()`
for the kind of recurring timer that [threading.md](threading.md) describes, are callable only while the thread
initialises, in `on_initial_event` or `on_app_ready_event`. Each hands out the timer number and puts a `CreateTimer`
command on the reactor's queue; the reactor creates the timer's descriptor unarmed, registers it with epoll, and records
it in its table of timers. Locks, allocation and system calls are acceptable here, because this is start-up. Calling
either once the thread is operational throws `PreconditionAssertion`, so a timer created during the day is found by
the first test that does it.

Timer numbers are handed out by the thread that creates them. Thread *n* numbers its timers from *n* × 65,536 + 1
(`timers_in_a_block` in `TimerID.hpp`); the reactor's own housekeeping timer is number 1, in the block of thread 0. No
two threads can hand out the same number, so handing them out needs no lock. The highest thread id that can have
timers is 32,767, and one thread can create up to 65,535.

## 5. Starting and stopping a timer

- `start_timer(TimerID id, std::chrono::microseconds interval)` puts a `StartTimer` command on the reactor's queue,
  and the reactor calls `timerfd_settime` on the descriptor it already has. Starting a timer that is running arms it
  again from now. A one-off timer of no interval rings at once.
- `stop_timer(TimerID id)` puts a `StopTimer` command on the queue, and the reactor disarms the descriptor. Stopping a
  timer that is not running does nothing.
- `timer_is_running(TimerID id)` says whether the timer will ring. A one-off timer stops counting as running when its
  ring is taken from the queue, before `on_timer_event` is called, so the handler may start it again.
- Each throws `PreconditionAssertion` when given an id this thread did not create.
- The timer's type, one-off or recurring, was fixed when it was created.
- Timers are destroyed, and their descriptors closed, only when the thread shuts down.

None of them takes a lock, allocates, or makes a system call on the application thread. On the reactor thread a start
or a stop is one system call, `timerfd_settime`, and a lookup in the reactor's table of timers.

## 6. A ring from an earlier start

A timer can ring just before it is stopped or started again, leaving its ring in the application thread's queue. The
application would then act on a ring for a start it has since replaced: a logon timeout firing after the logon
arrived, for example. The timer's number is the same from one start to the next, so the number alone cannot tell the
two apart.

Each timer keeps an arming number, on the application thread, of a type of its own (`TimerArmingNumber.hpp`), so
that it cannot be mixed up with any other number. Every `start_timer`, and every `stop_timer` of a running timer, moves
it on to the next number; the number after the largest is one, so it is never zero, the number a timer has before its
first start. The start command carries the number to the reactor, which keeps it beside the timer's descriptor and puts
it on each ring (`EventMessage::create_timer_event` takes it). When the ring reaches the application thread, the
framework compares its number with the timer's, and drops a ring whose number is out of date, or for a timer that is
not running, before `on_timer_event` is called, logging at Debug. The number is an integer kept with the timer, so the
comparison costs nothing measurable.

The arming number is also how a timer's rings are combined while its thread is busy: the reactor sends no ring of a
start while one ring of that start is still waiting in the thread's queue ([one_timer_ring_waiting.md](one_timer_ring_waiting.md)).

## 7. Timers that belong to sessions

Sessions arrive and leave during the day, so their timers cannot all be created at start-up. Instead each thread that
needs them keeps a `DeadlineTable` (`DeadlineTable.hpp`): for each deadline, the time it falls due and a number the
thread chooses, which the gateways use for the session's connection id. The table creates one recurring timer while the
thread initialises, and checks its deadlines on it every 10 milliseconds. Session deadlines are counted in seconds, so a
tick of 10 milliseconds is precise enough, and adding or removing a deadline sends no command to the reactor.

- `add(delay, key)` returns a `DeadlineID`; `remove(id)` removes it, and does nothing for an id whose deadline has
  passed or been removed already, even if its place in the table now holds a newer deadline.
- On each tick, the table calls the thread back with the id and key of each deadline that has passed, and forgets it.
  A handler may add and remove deadlines, its own and others.
- The table's timer runs only while the table holds a deadline: the first deadline added starts it, and the tick that
  finds the table empty stops it. A gateway with no sessions waiting for anything has no tick.
- Room is allocated at start-up for the deadlines of the most members the thread accepts (`[members] most_connected`)
  times the most deadlines one session waits for at once: five in the FIX order gateway, one in the binary order
  gateway, and three for each configured session in the drop copy gateway. A table that is full grows to twice its
  size, which allocates on the thread, logs a Warning and counts the growth (`times_grown()`), and carries on. It does
  not refuse a deadline, because connections are accepted without limit, and only logons count against
  `most_connected`.
- Finding the deadlines that have passed is a look across the table, at most a few thousand entries, every 10
  milliseconds. The entries are held side by side with no gaps, so the look reads them in order from memory.

The gateways' session layers (`fix_session::FixSessionLayer`) ask their gateway for deadlines through
`SessionLayerOwnerInterface::add_session_deadline` and `remove_session_deadline`, and are told of one that has passed
through `FixSessionLayer::on_deadline`.

With timer numbers handed out by their threads (section 4) and the reactor's table of timers changed only by the
reactor thread, there is no lock on timers anywhere.

## 8. How it is checked

**Tests.**

- `TimerTest.cpp`: one-off and recurring timers ring as started and stop when stopped; one timer started and stopped
  20,000 times closes no other thread's file and rings only for its last start; a ring from an earlier start is
  dropped; `timer_is_running` is right at each point in a timer's life; creating a timer once operational, and using
  one the thread did not create, are refused; a timer keeps its one descriptor until shutdown; a timer checked between
  messages runs while its thread is flooded; a table of deadlines ticks only while it holds one; a deadline of 50
  milliseconds is acted on no earlier than it falls due and no more than a tick and a margin for scheduling after.
- `TimerArmingNumberTest.cpp`: the arming number after the largest is one, never zero.
- `DeadlineTableTest.cpp`: deadlines pass once with their ids and keys, removed ones never, an id that has passed
  leaves the newer deadline in its place alone, a handler may remove other deadlines, and a full table grows.
- `TimerHeapUseIntegrationTest.cpp`: a million starts and stops among three timers, and a million deadlines added and
  removed, allocate nothing on the application thread or the reactor thread. Its other two tests show that an
  allocation on each thread is counted, so the first cannot pass by counting nothing.
- Every new test was made to fail on purpose, by breaking what it checks, before it was relied on.
- Every HA scenario, in both orders of starting: on 23 December 2026, 163 of 163 with the primary matching engine
  first and 56 of 56 with the secondary first. And the integration tests that load the reactor's command queue and
  measure its fairness (`PduBurstIntegrationTest.cpp`).

**Measurements.**

- **The order round trip does not change.** Twenty runs on 23 December 2026, alternating the build from before this
  design with the build of it, each on fresh WALs, each 10 bursts of 1,000 orders at 1,000 a second from a load client
  pinned to cores 0 and 1, read from FIX gateway a's `order_round_trip_nanoseconds`. The medians of the ten runs of each:

  | | Before | After |
  |---|---|---|
  | 50th percentile | 79.36 µs | 79.59 µs |
  | 90th percentile | 88.00 µs | 87.96 µs |
  | 99th percentile | 89.90 µs | 89.92 µs |
  | Mean | 80.35 µs | 80.34 µs |

  The runs of one build differ from each other by more than the medians differ: at the 50th percentile, 78.64 to
  82.68 µs before and 78.12 to 83.18 µs after.
- **The table's tick costs 100 wakes a second, and nothing on the order path.** In each of those runs a session then
  stayed logged on with nothing to send for a minute. The gateway's threads slept and woke 6,508 times a second before
  and 6,607 after: the 100 a second of a tick of 10 milliseconds, which runs because the idle session holds its
  liveness deadline. Its processor time did not change, 1,021 milliseconds a second in both, because FIX gateway a is
  configured with `reactor_spin_before_block = "50ms"`: its reactor thread looks for work for 50 milliseconds before
  it sleeps, so anything that happens more often than that keeps it looking, and it used a whole core while idle
  before this design as well. A gateway configured not to spin, as the b instances are, wakes 100 times a second more
  while any session is logged on, and still sleeps between the wakes.
- **No heap use on the order path.** `scripts/heap_allocation_count.py` with its expectations, on 23 December 2026:
  none of the four application threads on the order path called the heap in its 60 seconds. The reactor threads
  called it between 240 and 481 times, as they did on 22 December before this design, from the reactor's
  housekeeping and not from timers ([BUG-0363](../bug_list.md#bug_0363)).
- **The soak.** `scripts/fix_session_soak.py --hours 4 --seed 56` on 23 December 2026, from 14:07, the venue started on
  fresh WALs without the order activity recorder: 159 rounds and 712 sessions (91 clean, 105 closed without a logout, 81 reset, 95 numbered too low, 89 left with a gap, 87 silent, 84 of bytes that are not FIX, 80 left open). Every probe was answered at the first attempt, each in under ten milliseconds. The gateway held 28 descriptors whenever no socket was left open, and two more for each one that was: 34 at the most, with three open. That is three more than the 25 of the soak of 14 November 2026, because every timer the gateway uses now has its descriptor from initialisation, and the number did not grow. Its resident memory was 264,552 kB at the start and 265,068 kB at the end, and stayed between 265,052 and 265,072 kB in the last two hours. It had the same six threads throughout, wrote no Error, and its table of session deadlines never grew. Of its 446 Warnings, 435 are [BUG-0364](../bug_list.md#bug_0364), which predates this design, and 10 come from the restart of the authentication services at the start and the venue's stop at the end. The other one is a session's deadline doing its work: a logon waited the five seconds its deadline allows for its numbering, and its deadline passed 0.3 milliseconds after it fell due, because the answer had gone to an earlier session of the same comp id left open by the soak ([BUG-0365](../bug_list.md#bug_0365)).

## 9. Decisions taken in building it

1. **The tick is 10 milliseconds,** the default of `DeadlineTable`'s constructor, which a thread can change.
2. **The old functions are gone.** Every application uses `create_timer`, `start_timer` and `stop_timer`, and
   `start_one_off_timer`, `start_recurring_timer`, `start_recurring_timer_checked_between_messages`, `cancel_timer` and
   `timer_registry_mutex_` no longer exist.
3. **The table of deadlines is looked across on each tick,** not ordered by deadline: a few thousand entries side by
   side cost little to read, and ordering them would cost something on every add and remove.
4. **A full table grows and warns,** rather than refusing a deadline (section 7).
5. **The table's timer runs only while it holds a deadline** (section 7).
