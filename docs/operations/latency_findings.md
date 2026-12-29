# Latency: what is established, and what is ruled out

What is known about this venue's latency, what measurement has ruled out, and what is still
unexplained. Each entry says what was measured and what follows from it, so that a change that has
already been tried and found not to help is not tried again.

A finding here is a measurement on the development workstation: a hybrid processor with eight
performance cores, paired as two hardware threads each, and sixteen efficiency cores. Where a
conclusion depends on that hardware, it says so.

---

## Where this stands

An order takes about **98 microseconds** from the moment a gateway reads it off a member's
connection to the first byte of its report going back. Of that:

| | |
|---|---|
| The venue doing its work: decoding, sequencing, the log commit, matching, encoding | about 14 us |
| Moving messages between four processes | about 84 us |

**So six sevenths of an order's life is spent in transit between processes on one machine**, and
that is the finding everything else here should be read against. Within it, a crossing between two
processes costs five to eight microseconds and there are four of them, so roughly 25 microseconds
is the kernel carrying bytes. The rest is threads handing messages to each other inside each
component.

**Every part of that path is now measured.** Both halves of every inter-thread hand-off, the
reactor's own send and receive work, how often a reactor looks for work, and each stage of an
order's journey. Two of the four legs between components account for themselves exactly: gateway
to sequencer to within 0.08 microseconds, sequencer to gateway to within 0.62.

**The other two cannot be accounted for, and not for want of an instrument.** Each figure is a
median over every message of its kind a component handled, and subtracting a median of one
population from a median of another is not valid arithmetic. Three instruments have shown this;
a fourth will not help. What would is measuring one order rather than averaging many, as
`order_path_elapsed_nanoseconds` already does for the stages.

**What is worth doing next is probably not more measurement.** With every reactor sleeping the
round trip measures 193.8 microseconds; with the settings and changes recorded below it measures
98, and what remains is dominated by a cost
that measurement can describe but not remove: four processes passing messages over loopback
sockets. The levers that would move it are architectural -- fewer process hops on the order path,
or a transport between components on one host that is not a socket. That is a design question and
it is not answered here.

---

## The instruments

| Metric | What it measures | Where to read it |
|---|---|---|
| `itc_queue_latency_nanoseconds` | A message arriving at an application thread: enqueue to dispatch | Every component whose application thread names a metrics scope: the sequencer, the matching engine and both order gateways |
| `reactor_command_latency_nanoseconds` | A command leaving an application thread for its reactor | Every component with metrics enabled |
| `order_round_trip_nanoseconds` | Order off the connection to the first byte of its report | The gateway that received it |
| `order_path_elapsed_nanoseconds` | How far through the venue an order was when it reached a given point | Every component on the path |

The hop is the sensitive instrument. It has roughly nineteen thousand observations in a run of six
thousand orders, so its median and 90th percentile are stable to within a few per cent between
runs of the same configuration. The round trip has exactly one observation per order, which is
what makes it comparable between runs but far too few for its tail.

**Do not draw conclusions from the round trip's 99th percentile at this sample size.** Six
thousand orders put sixty observations above it. Across six configurations it ranged from 471 to
3010 microseconds with no consistent relationship to what had been changed, including between the
two arms of one controlled comparison.

## How a comparison is run

```bash
taskset -c 0,1 python3 scripts/fix_load_client.py --port 9879 --orders-per-burst 6000 \
    --bursts 1 --rate 100 --cancel-ratio 0.9 --drain 4 --first-cl-ord-id <unused range>
```

Four rules, each of which has produced a wrong answer when broken.

**Pin the load client.** An unpinned client is not a fixed condition, so two unpinned arms are not
the same experiment run twice. Pinned to processors 0 and 1, three runs agreed on the hop's 99th
percentile to within 0.15 microseconds; five unpinned runs of the same load spanned fifteen
microseconds. The client's own placement also decides which hardware encodes the orders, which is
how a comparison between two boot configurations acquires an uncontrolled variable.

**Discard the first run.** It is always cold.

**Compare hop means only when the observation counts are close.** Every message dequeued produces
exactly one observation and nothing is batched, so about eleven thousand four hundred observations
per run are per-message and constant while the rest scale with how many socket reads the arriving
orders are spread over. A quicker client packs more messages into each read and so produces fewer
observations, which moves the mean without anything in the venue having changed.

**Read the histogram by subtracting the component's own metrics endpoint either side of the run**,
rather than through Prometheus, so that nothing depends on scrape alignment.

**Check the machine's power settings first.** They do not survive a reboot, and without them every
figure below is wrong by a factor of five to seven.

    python3 scripts/measurement_machine.py              # which state is this machine in?
    sudo python3 scripts/measurement_machine.py --on    # make measurements mean something
    sudo python3 scripts/measurement_machine.py --off   # put it back afterwards

They are deliberately not left switched on. Disabling the deep idle states costs power and fan
noise continuously, and on a machine used for anything else that is a poor trade for most of its
life. Switch them on for a measuring session and off after it.

Forgetting is the failure that actually costs something, because it is silent: the run completes,
the report renders, and the figures are simply untrue. So `perf_run.py` refuses to start on a
machine in that state, and `fix_load_client.py` says so before it connects.

---

## Established

### An idle machine is slow to start again, and that is most of the round trip

At 100 orders a second an order arrives every 10 milliseconds. Every thread on the path has
time to fall asleep between one order and the next, and starting again costs far more than
any of the work the venue does.

Measured without the venue at all, by two processes passing a 400-byte message back and forth
over a loopback socket, each pinned to a core of its own:

| Gap between messages | Round trip |
|---|---|
| none, sent back to back | 8.4 us |
| 100 us | 8.6 us |
| 400 us | 9.2 us |
| 600 us | 9.3 us |
| 800 us | 26.3 us |
| 1 ms | 49.5 us |
| 10 ms | 50.3 us |

**The same exchange costs six times as much once the receiver has been idle for a
millisecond**, and the change happens somewhere between 600 microseconds and 1 millisecond.

The venue shows the same thing. Driven hard enough that its threads stop sleeping, it answers
in less than half the time:

| Offered rate | Gap between orders | First leg | Round trip |
|---|---|---|---|
| 100 per second | 10 ms | 50.3 us | 193.8 us |
| 400 per second | 2.5 ms | 35.7 us | 164.5 us |
| 800 per second | 1.25 ms | 47.2 us | 191.9 us |
| 1200 per second | 0.83 ms | 17.1 us | 89.6 us |

**Read every other figure on this page in that light.** They were all taken at 100 orders a
second, so they describe a venue on an idle machine. Comparisons between them remain sound,
because both sides of each comparison paid the same charge, but the absolute numbers are not
what a busy venue would show.

**A core that has been idle executes at about one seventh of its speed for the first forty
microseconds after it is woken.** Measured by timing a fixed piece of dependent integer
arithmetic, in registers, touching no memory at all, in twelve equal pieces as the core wakes:

| | piece 1 | 2 | 3 | 4 | 5 onwards |
|---|---|---|---|---|---|
| busy, no gap | 2.19 us | 2.19 | 2.19 | 2.19 | 2.19 |
| after 10 ms idle, thread blocking | 15.09 us | 15.09 | 15.08 | 5.58 | 2.20 |
| after 10 ms idle, thread polling | 2.20 us | 2.42 | 2.68 | 2.68 | 2.68 |

The ratio names the cause exactly: 15.09 divided by 2.19 is 6.89, and 5500 MHz divided by
6.89 is 798, which is the 800 MHz an idle core reports. It is the clock, not cold cache --
nothing in that loop can miss one.

**It is the thread blocking that does it, not the gap.** The third row has the same 10
millisecond gap as the second and runs at full speed from the first instruction, because a
thread that polls never lets its core go idle. Polling settles about 20 per cent below peak,
at the turbo frequency a core sustains under continuous work, which is a small price against
a sevenfold penalty.

What it is not: the processor's deep idle states, which are switched off, and the two that
remain cost a microsecond to leave. Nor the socket, at 4.2 microseconds one way when busy.
Nor waking a thread, which a futex round trip puts at about 1.7 microseconds each way.

**Raising the frequency floor does not help.** `min_perf_pct` has no effect on this machine,
where `intel_pstate` runs in active mode with hardware P-states -- it is accepted and never
reaches the per-processor policy. Setting `scaling_min_freq` to the maximum on all eight
performance cores does reach it, and still changes nothing: the hardware chooses frequency
from observed utilisation, and a core whose thread is blocked has none. It moved the knee in
the loopback measurement from 800 microseconds of idleness to about 1.2 milliseconds and left
the venue at 100 orders a second exactly where it was, at 193 microseconds. Not worth the
power it costs.

### Power settings dominate everything else

The governor and the processor idle states are worth more than every other finding on this page
put together.

```bash
cpupower frequency-set -g performance
cpupower idle-set -D 100
```

With the `powersave` governor the processors run at 800 MHz to 1.6 GHz against a 5500 MHz maximum.
With idle states C2 and C3 enabled, a core that has gone to sleep costs 127 or 1048 microseconds
to wake, and every hop in this venue hands work to a thread that may be asleep.

| Round trip | Before | After |
|---|---|---|
| median at 50 orders/s | 981.5 us | 185.6 us |
| 90th percentile at 50 orders/s | 2228.8 us | 310.5 us |
| median at 740 orders/s | 397.4 us | 157.8 us |
| 90th percentile at 740 orders/s | 899.5 us | 235.2 us |

**This also accounts for latency being worse when traffic is sparse**, which is backwards for
queueing and is not explained by thread wakeup alone. With the default settings the median at 50
orders per second is more than twice the median at 740; with the settings above the two are within
30 microseconds of each other. A quiet period gives a core time to fall into a deep
idle state, and the first order after the quiet period pays for waking it.

**Neither setting survives a reboot.** Both must be re-applied before anything is measured.

### Almost all of the round trip is moving messages between processes

Each component records how long an order had been inside the venue when it reached that
component, all counted from the moment the gateway read it off the client connection, so the
difference between two of them is the time spent in between. See `order_path_elapsed_nanoseconds`
in [metrics.md](metrics.md).

Measured over a thirty-minute trading-day session driving both gateways in lockstep at identical
rates, 234,000 orders through each, with the reactor threads polling for work as they are
configured to do. The session moves through the phases a trading day has, from fifty orders a
second to three hundred, so these medians are taken across that whole range rather than at one
rate.

| Stage | Median | |
|---|---|---|
| Gateway decodes and validates the order | 3.79 us | work |
| Gateway to sequencer | 18.89 us | transport |
| Sequencer, including the log commit | 1.38 us | work |
| Sequencer to matching engine | 13.91 us | transport |
| Matching engine matches | 3.40 us | work |
| Matching engine to sequencer | 24.42 us | transport |
| Sequencer handles the report | 6.21 us | work |
| Sequencer to gateway | 29.30 us | transport |
| Gateway encodes the report and sends it | 0.88 us | work |
| **Round trip** | **102.19 us** | |

**About 87 microseconds is spent moving messages between processes and about 16 doing work.** The
matching is 3.40 of it and the write-ahead log commit is inside the sequencer's 1.38.

The legs sum to 102.19 against a measured round trip of 102.19, which is the check that the points
are where they are meant to be. If they ever stop adding up, a point is in the wrong place.

The gateway's decode is measured on the FIX gateway. The sequencer and matching engine checkpoints
carry no label saying which protocol an order arrived by, so every other row is both gateways
pooled. The binary gateway decodes in about 0.05 microseconds, so for an order arriving that way
the first row is very nearly zero and the leg after it is correspondingly longer.

**Eighty-five per cent of what remains is transport, and it is not the socket.** A message over the
loopback interface costs about 4.2 microseconds one way when the receiver is busy, so four hops
should cost somewhere near 17 microseconds rather than 87. Every hop is on one machine over
127.0.0.1, so no network card is involved in any of it and nothing a card could do would change it.
Where the rest of the time goes is the largest open question about this venue's latency.

The outbound legs cost about twice the inbound ones -- 24.42 and 29.30 against 18.89 and 13.91 --
and that is not explained either.

### Most of the transport cost is the hand-off out of a component, not the socket

Every message a component sends crosses two inter-thread hand-offs and one socket. The
application thread does not touch the socket: it puts a command on the reactor's queue and wakes
the reactor, and the reactor does the writing. At the far end the receiving reactor reads the
socket and puts the message on its own application thread's queue.

| Direction | Metric |
|---|---|
| Application thread to its reactor, on the way out | `reactor_command_latency_nanoseconds` |
| Reactor to its application thread, on the way in | `itc_queue_latency_nanoseconds` |

Over 6,000 orders at 100 per second, the outward half costs several times the inward one:

| Component | Out: application thread to reactor | In: reactor to application thread |
|---|---|---|
| sequencer | 13.27 us | 2.34 us |
| matching engine | 6.55 us | 3.56 us |
| FIX order gateway | 6.50 us | 3.39 us |

Medians. The order path crosses eight of these hand-offs, which comes to about 51 microseconds
against the 87 the stage profile attributes to moving messages between processes. Four socket
crossings at the measured 4.2 microseconds each account for about 17 more.

**The wait is on the order's own critical path, not merely somewhere in the component.** Raising
one component's `quiet_spins_between_polls` from 64 to 4096 raised its own outward hand-off from
13.27 microseconds to 100.44 and the round trip from 99.74 to 367.93. An order crosses the
sequencer twice, so a hand-off charge appearing twice over is what that looks like.

The figure pools every command a component sends, including replication and the external
subscriber stream, which no member waits for. So it describes the queue the order's own command
sits in rather than the order's command alone.

### A polling reactor should find a send itself rather than be told

An application thread that wants something sent puts a command on its reactor's queue. Waking the
reactor to look at it costs a system call on the sending thread and another on the reactor to
drain the wakeup descriptor. A reactor that is polling is already going round a loop and will find
the command by itself, so both are avoidable: it checks the queue every time round, including
between the quiet spins, and the sender skips the wakeup while the reactor says it is polling.

Over 6,000 orders at 100 per second, first run discarded, client pinned:

| | Before | After |
|---|---|---|
| Round trip, median | 99.74 us | 93.66 us |
| Matching engine, application thread to reactor | 6.55 us | 4.09 us |
| Gateway, application thread to reactor | 6.50 us | 6.09 us |

The round trip is repeatable: two runs of the changed venue gave 93.66 and 93.50 microseconds.

**The sequencer's own hand-off cannot be read from this.** Two runs of identical code gave 19.14
and 10.57 microseconds, so the figure is not stable between runs at this sample size and nothing
should be concluded from a difference in it either way. The sequencer sends roughly eight commands
per message, far more than the other components, and how they fall into batches evidently varies.

### A component's two threads belong on one physical core

Each component has two hot-path threads, the reactor thread and the application thread, and they
exchange messages constantly. On the two hardware threads of one physical core they share the
level-one cache and the handoff is nearly free; on different physical cores every message crosses
a cache boundary.

| | One thread per physical core | Each component's two threads on one core |
|---|---|---|
| hop mean | 7.17 / 6.96 us | 6.53 us |
| hop 99th percentile | 46.34 / 45.55 us | 40.35 us |
| round trip median | 175.95 / 177.20 us | 165.15 us |

Sharing a physical core is not in itself contention: it depends who the sibling is. Two threads of
one component cooperate, two threads of different components compete. The policy `deploy.py`
implements follows from that — a component's threads fill one physical core, and a physical core
is never shared between components. See
[cpu_pinning_anti_affinity.md](../framework/cpu_pinning_anti_affinity.md).

### Binary decoding costs far less than FIX decoding

Measured with `dashboard_load.py --mode compare` at matched rates on
`order_ingress_to_forward_nanoseconds`, which covers the gateway's own work of parsing, validating
and building the envelope:

| | FIX | Binary | Ratio |
|---|---|---|---|
| mean | 10.20 us | 0.18 us | 57x |
| median | 4.75 us | 0.14 us | 34x |
| 90th percentile | 33.82 us | 0.42 us | 81x |

The spread matters more than the mean: FIX ranges over about 44 microseconds between its median
and its 99th percentile, binary over about 0.8. The supported claim for a binary interface is
lower processor cost per order and far less variation, not a faster end-to-end result — see
**Unexplained** below.

---

### A reply goes on the connection the request arrived on

The leading sequencer holds each order until its follower has acknowledged the order's record, so the
follower's acknowledgement is inside every order's round trip. When the follower sent its
acknowledgements on one of its two connections to the leader and the leader's records arrived on the
other, so that records and acknowledgements crossed on two connections, the round trip's median was
about 8 microseconds higher than with both on one connection: 130.0 to 132.5 microseconds against 122.8
to 128.4 for the build before, measured either side of it, with the primary matching engine leading
throughout. Sending each acknowledgement on the connection its record arrived on removed the difference:
122.5 to 125.2 against 125.1 to 128.8. Why two connections cost more than one is not established; the
measurement is the reason the library's replicated WAL answers on the arriving connection
([replicated_wal_in_the_library.md](../availability/replicated_wal_in_the_library.md), section 5.2).

### Checking every command against the WAL costs about 0.3 microseconds

The leading sequencer checks every command against its record of the day's command identifiers before
giving it a number, so that no command is sequenced twice. Timed with the steady clock around the check
in the leading sequencer, with the record at the size the venue reserves (200 million identifiers,
6 GiB), over two runs of the comparison above, the check takes 295 nanoseconds at the median, 410 at the
90th percentile and 550 at the 99th; reading the clock costs 10. That is about a quarter of one per cent
of the round trip, smaller than the difference between two measurements of the same build, so it cannot
be seen in the round trip itself.

Most of it is one read of main memory. Measured on its own with `command_check_cost`, a lookup that does
not find the number takes 111 to 113 nanoseconds in the record of 6 GiB and 11.5 in one small enough to
stay in the processor's caches. The rest is that at 100 orders a second the sequencer's code and data
are no longer in the caches when the next order arrives, as in the first finding above.

Reading the one WAL record that proves a match takes about 6.5 microseconds with the segment in the
page cache and about 0.2 milliseconds from the disk, however many segment files the WAL directory
holds. It happens only for a command sent again that the WAL holds and for a reused `ClOrdID`. A
reader that lists the directory each time it is opened, or asks for the whole 4 MiB segment to be read
ahead, takes up to 3 milliseconds from the page cache and 6 from the disk on a day's WAL
([BUG-0224](../bug_list.md#bug_0224);
[one_check_against_sequencing_twice.md](../availability/one_check_against_sequencing_twice.md),
section 8, step 5).

### Dividing the matching engine into parts costs nothing measurable

Steps 2 to 6 of [dividing_the_sequencer_and_matching_engine.md](../venue/dividing_the_sequencer_and_matching_engine.md)
moved the matching engine's report sending, catch-up, role and checks out of `MatchingEngineThread` into parts, which
the thread reaches through interfaces, so through virtual calls on the order path. Measured on 3 November 2026 with the
machine in measuring mode, by the method above: one deployment, with only the matching engine binary differing between
the two arms, the engine built from the code before step 2 against the engine after step 6, in six sessions taken in
turn (old, new, old, new, new, old), each with cleared WALs, a warm-up run that was discarded, and two runs of 6000
orders at 100 a second.

| Engine | Round trip, median | 90th percentile | Engine's own time, order in to acknowledgement out (mean) |
|--------|--------------------|-----------------|------------------------------------------------------------|
| before step 2, three sessions | 106.7 to 107.0 µs | 113.7 to 114.3 µs | 2.7 to 3.0 µs |
| after step 6, two sessions | 106.8 to 107.1 µs | 113.9 to 114.5 µs | 2.6 to 3.0 µs |

A third session of the new engine was slower, with a median of 108.2 and 110.4 µs and a 90th percentile of 121 and
128 µs. Orders in its slower run reached the sequencer later too, 18.8 µs against 17.5, which is before the engine is
reached, and the two sessions of the same binary either side of it were as fast as the old engine, so it is a variation
between sessions, not a cost of the code. It is why a comparison takes more than one session of each arm.

### Dividing the sequencer into parts costs nothing measurable

Steps 7 to 16 of [dividing_the_sequencer_and_matching_engine.md](../venue/dividing_the_sequencer_and_matching_engine.md)
moved nine parts out of `SequencerThread`, among them the holding and releasing of orders and the check of each
command against the WAL, which every order passes through, reached through interfaces, so through virtual calls on the
order path. Measured on 4 November 2026 with the machine in measuring mode, by the method above: one deployment, with
only the sequencer binary differing between the two arms, the sequencer built from the code before step 7 (fd3769e)
against the sequencer after step 16 (8ef21af), both loading the same library, in six sessions taken in turn (old, new,
old, new, old, new), each with cleared WALs, a warm-up run that was discarded, and two runs of 6000 orders at 100 a
second, nine in ten cancelled.

| Sequencer | Round trip, median | 90th percentile | Sequencer's own time, order in to order out (mean) |
|-----------|--------------------|-----------------|-----------------------------------------------------|
| before step 7, three sessions | 101.3 to 104.9 µs | 112.3 to 113.4 µs | 40.6 to 42.0 µs |
| after step 16, three sessions | 100.3 to 104.8 µs | 112.1 to 113.1 µs | 40.4 to 41.1 µs |

The medians average 103.2 µs before and 102.8 µs after. Both arms drift down by about 4 µs from the first session to
the last, so the difference between them is within the variation between sessions, not a cost or a saving of the code.

### A working matching engine never goes a whole second without progress while it has work

The leading sequencer asks the engine orders are routed to for its position once a second and judges it stopped once it
has gone the stall limit without progress while it had work
([a_matching_engine_that_stops_working.md](../availability/a_matching_engine_that_stops_working.md), section 4.4). The
limit has to be longer than the longest a working engine goes without progress, so that was measured: every
`ha_test.py` scenario records it, from the sequencer's test events, at the granularity of one round, a second.

| Run, 22 November 2026 | Scenarios with working engines | Longest without progress |
|---|---|---|
| Primary engine leading first | 119 | 1,000 ms, in scenarios 48 and 97; 0 in every other |
| Secondary engine leading first | 48 | 0 in every one |
| Primary engine leading first, on the final code | 120 | 999 ms, in scenario 97; 0 in every other |

The stall limit is 3 seconds, three times the longest of these. The measurement is at the granularity of one round, a
second, and covers the workloads the scenarios apply, so the margin is supported by those workloads; it is not a bound
on every pause a working engine could make. The five scenarios that stop an engine on purpose, 119
to 123, are left out. So is scenario 77 in the first run, where a
working engine was judged stopped for 31 seconds without sending reports: those were reports it held only for the
sequencer that did not lead, which the judgement now leaves out, and the scenario now measures 0. The load scenarios,
115, 116 and 124, the last with the sequencers slowed so that the engine is held up behind them for 91 rounds, all
measure 0.

Two things made these figures what they are, both found by measuring. Rounds run on a timer checked between messages:
on an ordinary timer they waited behind the sequencer's backlog of reports, for up to 18 seconds in scenario 116, and a
working engine looked still for up to 7. And reports the sequencer receives count as progress, because an engine
pausing while its reports wait to be written answers its query late while its reports keep arriving.

### Waiting for the follower sequencer costs about 40 microseconds, and a heavy load costs more

The leading sequencer does not send an order on to the matching engine as soon as it has written the order to its own
WAL. It holds the order until the follower sequencer confirms that it has written the order to its WAL as well, and
only then sends it on (`send_held_order_to_matching_engine` in `applications/sequencer/SequencerThread.cpp`). That
guarantees that every order the matching engine acts on survives the loss of the leading sequencer. The time this
takes is the gap between the sequencer's `order_in` and `order_out` checkpoints.

Measured on 4 December 2026 with one million iterations of a loop that sends a new order and then cancels it, all on
one FIX session to `fix_order_gateway_b`, at about 6,000 iterations a second: 6,000 new orders and 6,000 cancels
arriving each second, and 12,000 execution reports going back. The primary sequencer and matching engine were
leading and the secondaries following. Every one of the million orders was processed, and nothing was refused,
throttled or dropped. Each stage is the difference between the medians of two neighbouring checkpoints, all taken
over the same million orders:

| Stage | Median |
|---|---|
| Gateway reads the order and sends it to the sequencer, of which decoding is 4.8 | 42.0 us |
| **Sequencer holds the order until the follower sequencer confirms it** | **41.9 us** |
| Sequencer to matching engine | 20.7 us |
| Matching engine matches | 2.1 us |
| Matching engine to sequencer | 27.0 us |
| Sequencer handles the report | 2.1 us |
| Sequencer to gateway | 39.2 us |
| Gateway encodes the report and sends it | 2.9 us |
| **Round trip** | **177.9 us** |

The stages add up to the measured round trip of 177.9 microseconds. The round trip's percentiles over the run are
236 microseconds at the 90th, 299 at the 99th and 875 at the 99.9th.

**The wait for the follower is about 40 microseconds whatever the rate.** It is 41.9 microseconds at the median at
6,000 orders a second, and the measurement of 4 November above gives a mean of 40.6 to 42.0 at 100 a second. It
is not the disk: the leading sequencer's own write to its WAL takes under 1 microsecond at the median and 4.4 at the
99th percentile over the same run. What remains is the order travelling to the follower sequencer and the
confirmation travelling back, which is two more crossings between processes and the hand-offs between threads on
each side. Against the table in "Almost all of the round trip is moving messages between processes" above, which
was measured before the sequencer waited for its follower and gives 1.38 microseconds for the sequencer's stage,
this is the cost of the follower's guarantee: about 40 of the round trip's 103 microseconds at 100 orders a second.

**Under heavy load the round trip grows from about 103 microseconds to 178, and the growth is in the four trips
between processes.** The sequencer's wait does not grow, and the venue's own work stays at about 12 microseconds.
It is not orders queueing in front of the threads: over the same run the number of messages still waiting behind
one taken off a thread's queue is 0 at the median and about 2 at the 99th percentile for the gateway, the sequencer
and the matching engine, and the wait to be taken off the queue is 3 to 8 microseconds at the median. Where inside
each trip the extra time goes is not measured.

**This run does not show the venue's capacity.** The queues in front of the threads were nearly empty throughout, so
the venue was not saturated, and the rate of 6,000 a second was the rate the load client sent at.

Every message between components on this machine also passes through the firewall rules of a VPN client, which stay
loaded while the VPN is disconnected, and every message pays for them twice, once leaving and once arriving. Every
figure on this page includes that cost, so comparisons between figures on this page remain fair, but a machine without
those rules would give lower figures. How much lower is not measured: measuring it needs the VPN client's service
stopped for one run and started again afterwards.

### With four sessions the venue carries about 19,000 iterations a second, and the sequencer is where orders wait

Measured on 4 December 2026, from about 11:34:05 to 11:37:35, with four FIX sessions at once on `fix_order_gateway_b`,
comp ids `LOADCLIENT-1` to `LOADCLIENT-4`, each running a million iterations of a loop that sends a new order and then
cancels it. Together they sent about 19,000 iterations a second: 38,000 FIX messages a second arriving and 38,000
execution reports a second going back. The gateway received exactly 4,000,000 new orders and sent exactly 8,000,000
execution reports, the matching engine processed 4,000,000 orders, and nothing was refused, throttled or dropped.

| Round trip | One session, 6,300 a second | Four sessions, about 19,000 a second |
|---|---|---|
| Median | 180 us | 491 us |
| 90th percentile | 238 us | 765 us |
| 99th percentile | 298 us | 4.2 ms |
| 99.9th percentile | 713 us | 60 ms |

Each stage below is the mean over the run of the median at each checkpoint, read from the "Where the time goes" panel,
minus the one before it:

| Stage | One session | Four sessions |
|---|---|---|
| Gateway reads the order and sends it to the sequencer | 42 us | 123 us |
| Sequencer waits for the follower sequencer to confirm the order | 42 us | 110 us |
| Sequencer to matching engine | 21 us | 61 us |
| Matching engine matches | 2 us | 3 us |
| Matching engine to sequencer | 27 us | 64 us |
| Sequencer handles the report | 2 us | 3 us |
| Sequencer to gateway | 40 us | 120 us |
| Gateway encodes the report and sends it | 3 us | 2 us |
| **Round trip** | **180 us** | **486 us** |

**The venue's own work does not grow with the load; the waiting does.** Matching, handling the report and encoding it
stay at 2 to 3 microseconds each, and the leading sequencer's write to its WAL is 3.8 microseconds at the 99th
percentile.

**The waiting is centred on the sequencer.** The three stages that grow most all begin or end there. Thirty seconds
into the run, the number of messages still waiting behind one taken off a thread's queue was 50 at the 99th percentile
for the sequencer, 32 for the gateway and 15 for the matching engine, against about 2 for each with one session. The
sequencer is the one component that handles every message on the path, every order, cancel and report, and it also
sends each one to the follower sequencer. So it is the likely limit on how many messages a second this venue can take
on this machine, which this run puts close to 20,000 iterations a second. That is not yet shown: it needs a run at a
higher rate that the venue fails to keep up with.

**The wait for the follower sequencer grows from 42 to 110 microseconds,** because the follower is as busy as the
leader and each confirmation waits its turn behind the messages before it.

### On this machine, memory-heavy work on the other cores slows the whole order path

The order path's components run on cores 2 to 15, the performance cores of this Intel Core i9-14900F, and everything else on
cores 16 to 31, its efficiency cores. The two groups share no core, but they share the processor's 36 MB cache and its path to
memory. Two loops copying 64 MB over and over on cores 16 and 17 make the median round trip 95.4 µs against 79.4 to 82.6 with
nothing there; two loops that only compute, keeping those cores as busy, make it 84.4. Every stage of the path slows by about the
same share. The order activity recorder, Kafka and the order viewer, which the development environment runs on those cores, add
5 to 8 µs at the median for the same reason ([BUG-0353](../bug_list.md#bug_0353)). A latency figure on this machine is therefore
measured with nothing heavy running on the other cores, and figures are compared only between runs made under the same
conditions.

### Writing a record to the WAL, and checking one, is mostly its checksum

Every WAL record ends with a checksum of its header and payload, written by the component that writes the record and
computed again by every component that reads it. `bin_benchmarks/wal_append_cost` times `Wal::append` alone, pinned to
one core, for the payload sizes the venue writes. Computed a byte at a time from a table, as CRC-32, the checksum takes
about 1.47 nanoseconds a byte and, in a `perf` profile of a 513-byte record, 40.2% of the samples against 0.3% for
copying the record: nearly all of an append. Computed as CRC-32C with the processor's `crc32` instruction, eight bytes
at a time, which is how it is computed now ([BUG-0357](../bug_list.md#bug_0357)), a 513-byte execution report takes 54
to 55 nanoseconds to write against 788 to 789, and a 900-byte record 85 to 86 against 1,355.

The order's round trip at FIX gateway a, five alternating runs of each library in one installation, with the order
activity recorder not running and the load client pinned to cores 0 and 1: 77.9 to 79.0 microseconds at the median
against 82.2 to 83.1, and 89.8 against 90.0 at the 99th percentile. The leading sequencer's own writes of the order and
its report account for about 1.3 microseconds of the 4.2 saved at the median. The rest comes from the other places the
same records are written and checked on an order's path, the follower sequencer and the matching engine among them;
how it divides between them is not measured.

Copying each record of more than 512 bytes through a buffer allocated from the heap before writing it
([BUG-0323](../bug_list.md#bug_0323)) cost 35 to 45 nanoseconds a record in the same benchmark, and made no difference
the round trip could show.

## Ruled out by measurement

### Looking for work more often

A polling reactor spins quietly between one look for work and the next, and
`reactor.quiet_spins_between_polls` sets how many spins. At the default of 64, and a measured
30.1 nanoseconds per spin, that is about 1.9 microseconds between looks.

Lowering it to 8 changed nothing: a round-trip median of 101.31 microseconds against 99.74, and
the outward hand-off unmoved at 14.57 microseconds against 13.27. Both differences are within the
run-to-run spread.

The setting does work, and the control proves it: raised to 4096 it took the same hand-off to
100.44 microseconds and the round trip to 367.93. It is simply already small enough at 64 that
whatever else the hand-off costs swamps it. Looking more often only buys back time that is not
being spent.

### The reactor being slow to come back and look

The reactor notices nothing between two calls to `epoll_wait`, so a message from another process
waits for the next one, and on average half that interval. If that interval were long it would
explain the twenty-two microseconds unaccounted for between the matching engine and the sequencer.
It is not. `reactor_lap_nanoseconds`, over 6,000 orders at 100 per second:

| Component | Laps | p50 | p90 | p99 | mean |
|---|---|---|---|---|---|
| gateway | 25,434,461 | 3.28 us | 4.66 us | 4.97 us | 2.53 us |
| sequencer | 25,279,343 | 3.19 us | 4.64 us | 4.97 us | 2.55 us |
| matching engine | 25,379,464 | 3.50 us | 4.70 us | 4.97 us | 2.54 us |

Every reactor comes back about every three microseconds, the tail reaches five, and all three
agree. A message waits about 1.6 microseconds on average to be noticed, which cannot be a
twenty-two microsecond leg.

**The figure also corroborates two earlier measurements it was not designed to test.** Sixty-four
quiet spins at the 30.1 nanoseconds measured for one `PAUSE` is 1.9 microseconds, and asking the
kernel costs about one more. That is the three microseconds observed, from two numbers taken by
different means on different days.

### Kernel core isolation

`isolcpus=2-15 nohz_full=2-15 rcu_nocbs=2-15 irqaffinity=0,1,16-31` has been measured and is not
applied. The boot command line is stock.

The reasoning for it is sound and remains true: pinning a thread to a processor reserves that
processor for the thread, not from anything else, and only `isolcpus` stops unrelated work being
scheduled there. It simply does not pay here. Measured with the same deployment and the load
client pinned in both arms:

| Hop, client pinned to processors 0 and 1 | With isolation | Without |
|---|---|---|
| mean | 8.63 / 8.41 us | 6.75 / 7.15 / 6.72 us |
| median | 2.50 / 2.49 us | 2.53 / 2.64 / 2.66 us |
| observations | 18,801 / 18,583 | 19,211 / 18,986 / 19,008 |

Isolation costs about 1.7 microseconds of the mean, a fifth, and the median is unchanged, so the
whole of the cost sits above the median. The round trip's median was 175.6 to 180.1 microseconds
in every arm, with and without, which is to say a member experiences no difference at all.

It is not free to leave in place either. With `isolcpus` every unpinned process is confined to
processors 0, 1 and the efficiency cores, so a build loses the performance cores, and three
concurrency tests fail: `ExpandableSlabAllocatorTest.RepeatedSingleChunkAllocDeallocOfCurrentSlabDoesNotHang` livelocks,
`MirroredBufferTest.ExposeStaleHeadVisibilityRace` hangs, and
`CpuPinningTest.PinToDisallowedCoreFails` fails because the allowed set has changed underneath it.

### The cost of entering the kernel under `nohz_full`

`nohz_full` genuinely makes every kernel entry dearer, and removing it genuinely removes that cost.
Measured with the venue stopped, using a `getpid` loop and a futex round trip pinned to one
physical core's two hardware threads:

| | Processors 0 and 1 | Processors 4 and 5 | Processors 10 and 11 |
|---|---|---|---|
| `getpid` with `nohz_full` | 65.2 ns (housekeeping) | 82.8 ns (isolated) | 82.7 ns (isolated) |
| `getpid` without it | 57.2 ns | 57.9 ns | 58.1 ns |
| wake round trip without it | 3.47 us | 3.32 us | 3.15 us |

**And the venue did not speed up.** Three warm runs across two instances gave hop means of 10.97,
11.10 and 10.98 microseconds, against 10.49 and 10.68 with `nohz_full` still applied. The venue
does not enter the kernel often enough for a 25-nanosecond charge to reach the microseconds the
hop is measured in. The nanosecond figures were right; the conclusion drawn from them about the
venue was not.

### Spinning before blocking, as it was measured

`ApplicationThread` can spin on an empty queue before it blocks, which trades processor time for
the wakeup a blocked thread would otherwise pay. Measured with a sweep over seven windows, the
best of them was 200 microseconds: it caught about one wait in three, bought about 9 per cent of
the mean inter-thread hop, and nothing at all at the 90th or 99th percentile.

**That sweep could not have found the effect that matters, and the conclusion should not be read
as more than it is.** Every window tried was 200 microseconds or shorter, and the load was 100
orders a second, which leaves 10 milliseconds between one order and the next. A thread spinning
for 200 microseconds out of every 10 milliseconds is asleep for 98 per cent of the gap and starts
again from cold exactly as it would have done. Keeping a thread awake across a gap that long
means spinning for most of it, which costs a core, and the sweep never tested that.

So `spin_before_block` is left at zero, and what has been ruled out is the cheap version of it.
Whether a thread that never sleeps at all is worth the core it burns is an open question, and now
a measurable one: an idle core costs roughly 20 microseconds per hop to restart, and there are
four hops.

It is a field of the thread configuration with no key in any TOML file, set only in code, so
repeating the sweep means rebuilding.

Two things make a measurement of it lie, and both are easy to reach for. Printing from inside the
spin loop puts a blocking system call inside a measurement of blocking. Counting behind a modulo
gate reports that the spin never runs when what is wrong is the gate. Check the instrument against
a case whose answer is known before believing either.

### Where the load client runs, as an explanation for outliers

Without `isolcpus` nothing keeps the load client off the hot-path cores, and sampling its
placement directly shows it running on them, including the very processor the gateway's reactor
thread is pinned to. That is a true observation and it is not the explanation it appears to be:
the cleanest of eight runs, with two observations above 100 microseconds, was an unpinned run
sitting on exactly those cores, while another unpinned run had 155.

What the client's freedom produces is variance rather than a penalty, which is why pinning it is
part of the method and not a finding about the venue.

### Writing the follower's records on the reactor's thread

The leader holds each order until its follower has written and acknowledged it, so the follower's
write is inside every order's round trip. A follower can write each record on the reactor's thread as
it arrives and send the acknowledgement straight back, saving two hand-overs between threads; or it can
hand the record to the sequencer's thread, which writes it and hands the acknowledgement back. The first
breaks principles F1 and F3 in [design_principles.md](../design_principles.md) and needs two locks.

Measured with the method above, the primary matching engine leading in every arm, the build that wrote
on the reactor's thread gave medians of 124.3 to 124.9 microseconds and, measured again later, 124.6 to
127.6; the build that writes on the sequencer's thread gave 124.6 to 128.7. The two measurements of the
same build differ by as much as the two builds do, so writing on the reactor's thread saves nothing that
can be measured, and the follower now writes on the sequencer's thread
([replicated_wal_in_the_library.md](../availability/replicated_wal_in_the_library.md), section 3.2).

---

## Unexplained

### The crossing between two processes, and why it is not measured continuously

A send time carried in the frame header gives the crossing directly: the sending reactor writes
`CLOCK_MONOTONIC` nanoseconds as it hands the frame to the socket, and the receiving parser reads
it back as soon as the header is whole. The difference is the kernel's carriage of the bytes plus
however long the receiving reactor took to come back and look.

Measured that way, over 6,000 orders at 100 per second:

| Receiving component | Crossings | Median | 90th |
|---|---|---|---|
| gateway, reports from the sequencer | 12,008 | 5.74 us | 9.16 us |
| matching engine, orders from the sequencer | 12,105 | 7.66 us | 9.96 us |

**A crossing costs five to eight microseconds**, not the four measured between two processes doing
nothing else.

**The venue does not carry this, because the field costs more than it is worth.** Putting eight
bytes into every frame costs about four microseconds of the round trip -- see "Eight bytes on
every frame" below, where that is measured and the alternatives ruled out. Four microseconds of a
98 microsecond round trip is too much to spend on an instrument, so the field is not in the
header. Anyone wanting the figure again should add it, measure, and take it out, and should expect
every round-trip figure taken while it is in to be about four microseconds high.

A send time is only ever meaningful between processes on one host, since `CLOCK_MONOTONIC` is
system-wide on Linux and unrelated across machines. A reading that is negative or beyond a quarter
of a second has to be discarded rather than recorded.

### Adding up medians does not work, and three instruments have now shown it

With the crossing measured, a leg should be five measured parts and nothing left over. One is:

| Leg | Leg | Request wait | Send | Crossing | Receive | Queue | Left over |
|---|---|---|---|---|---|---|---|
| sequencer to gateway | 28.79 us | 12.26 | 3.84 | 5.74 | 2.79 | 3.52 | **0.62 us** |
| sequencer to matching engine | 15.29 us | 12.26 | 3.84 | 7.66 | 5.20 | 3.64 | **-17.31 us** |

Those crossing figures come from the send time described above, which the venue does not carry.
The rest of the columns are measured continuously.

The second is impossible, and it is impossible in a way that rules out a missing instrument
rather than suggesting one. **The receiving side alone -- crossing 7.66, receive path 5.20, queue
wait 3.64, totalling 16.50 -- already exceeds the whole 15.29 microsecond leg**, before the
sending component contributes anything.

**The reason is the arithmetic, not the measurements.** Every figure in that table is a median
over every message of its kind that the component handled. The matching engine's crossings
include replication and book updates as well as orders; its receive path and queue wait likewise.
Subtracting a median drawn from one population from a median drawn from another is not a valid
operation, and it happens to come out right only when one population dominates. That is why the
gateway leg closes and the matching engine leg does not.

**This has now been demonstrated three times with three different instruments**: separating the
sending half from the receiving half, separating what a member waits for from what nobody waits
for, and measuring the crossing directly. Each closed one more leg and left the same objection
standing. A fourth per-component histogram will not help.

**What would work is measuring one order rather than averaging many.**
`order_path_elapsed_nanoseconds` already does this for the stages: it stamps the same order at
successive points and every figure describes that order. The same approach inside the reactor --
checkpoints on the frames of the order path, counted from the same origin -- would give a profile
that adds up by construction, with no medians subtracted from one another.

### Eight bytes on every frame costs about four microseconds, and it is not understood

`PduHeader` grew from 24 bytes to 32 to carry a send time. Eight runs of the same load, alternating
between the two builds on one machine in one sitting:

| Header | Runs, round-trip median | Mean |
|---|---|---|
| 32 bytes | 100.98, 101.43, 101.73, 102.47, 104.49 | 102.22 us |
| 24 bytes | 97.58, 98.22, 98.22 | 98.01 us |

The lowest 32-byte run is above the highest 24-byte run, so the effect is real rather than run to
run variation. The 32-byte builds are also noticeably less repeatable: they span 3.5 microseconds
where the 24-byte builds span 0.6.

**It is the bytes, not the work done with them.** A third build kept the 32-byte header and did no
stamping and no recording: 101.43 and 102.47, which is the 32-byte figure. The clock reads and
histogram observations cost about 1.2 microseconds of the total; the rest follows the size of the
frame.

**Three things it is not.**

The allocator. No difference in expansions, slow-path allocations or slab chaining between the two
builds.

The gateway. Every gateway-local measurement is the same in both: its own decode and forward
within 0.13 microseconds, its request wait within 0.14, its send path within 0.01, its receive
path within 0.01, its queue wait within 0.04.

The outward path. The stages from the member to the matching engine agree between builds to within
0.25 microseconds. The difference accumulates entirely on the report path.

**What the traffic suggests.** Every PDU in the venue grew, and components send very different
numbers of them. Over one run of 23,377 orders and cancels: the gateway sent 46,861 PDUs, the
matching engine 35,455, and the sequencer 95,888 -- about four per message, because it also
replicates to the standby, feeds the subscriber stream and acknowledges the log. A per-PDU cost
would therefore fall most heavily where the sequencer works, which is where the difference appears.
That is consistent with the measurements and is not established by them.

**Why it matters beyond the instrument that found it.** If frame size has an effect of this
magnitude, it applies to any message that grows, not only to this one. Whatever is behind it is a
property of the message path.

### With four sessions the leading sequencer's write to its WAL sometimes waits tens of milliseconds for the filesystem's journal

In the four-session run described under "With four sessions the venue carries about 19,000 iterations a second", the
round trip's 99.9th percentile is 60 milliseconds. About 7,200 orders took more than 10 milliseconds, and about 5,000
more than 50.

**All of them came in one burst.** Counted in 10-second windows, every order over 10 milliseconds falls in the window
ending at 11:35:04, 60 seconds into the run. In every other window of the run, about 4 million orders in all, none
took more than 10 milliseconds. So the tail is one pause, not something spread through the run.

**The pause began in the leading sequencer.** In that window the wait of a message on the leading sequencer's queue
was over 1 millisecond for about 53,000 messages, against 4 in the window before, with waits of up to 50
milliseconds; and one or two of its WAL appends took between 10 and 50 milliseconds, where no append took over 1
millisecond in any other window. Every later stage of the order path grows only because it comes after the
sequencer. At the same moment free memory reached its lowest, about 800 MB, falling from 3.4 GB at the start of the
run as the page cache filled. That run's Quill logs and WAL segments no longer exist, so what the sequencer was doing
during the append is not known.

**Eleven runs on a newly started venue did not pause.** Measured on 11 December 2026, each run started from cleared
WALs and an empty book, with four sessions of a million place-and-cancel iterations on `fix_order_gateway_b`, as
before:

| Runs | Load client | Clients | Iterations a second | Median | 99.9th percentile | Orders over 10 ms |
|---|---|---|---|---|---|---|
| 1 | The FIX file client, sending as fast as it can | Pinned to processors 0 and 1 | about 20,500 | 450 us | 1.2 ms | 0 |
| 5 | `scripts/fix_load_client.py` at a fixed rate | Not pinned | about 18,100 | 299 to 304 us | 585 to 675 us | 0 in each |
| 5 | `scripts/fix_load_client.py` at a fixed rate | Pinned to processors 0 and 1 | about 18,100 | 294 to 299 us | 590 to 610 us | 0 in each |

The two sets of five alternate, so that anything changing through the session falls on both alike. Each run
recorded free memory and the kernel's count of threads made to reclaim memory themselves, once a second, and the
leading sequencer's WAL segments.

What these runs rule out, for a load of about 18,000 to 20,000 iterations a second on a venue started fresh:

- **Pinning the load clients makes no difference.** Pinned and unpinned runs at the same rate are alike at every
  percentile, and neither paused.
- **Starting a new WAL segment does not cause the pause.** Each run started about 1,100 segments of 4 MB, about five
  a second, and none paused.
- **Low memory does not by itself cause it.** In every run free memory fell to about 470 MB, lower than on 4
  December, and threads were made to reclaim memory themselves between 14 and 178 times in each run, without an
  order taking 10 milliseconds.

**The file client unpinned overloads the venue.** Sending as fast as it can without being pinned, the FIX file
client offers more than the venue takes: gateway b answers the excess with a session Reject, "the venue is busy: too
many commands are waiting to be answered", and two of the four clients give up when the gateway stops reading from
them. That is the gateway's flow control, and is why the runs compared above use `fix_load_client.py` at a fixed
rate, which offers the same load whether pinned or not.

**One of five runs on a venue that had already taken a million orders paused.** Five more runs, also on 11 December,
each first sent a million orders through the same four sessions at the same rate, waited a minute, and then ran
the same four million iterations with the clients pinned, without restarting anything. Four did not pause: median
295 to 298 microseconds, 99.9th percentile 571 to 587 microseconds, no order over 10 milliseconds. The fifth had
about nine short bursts, 20 to 40 seconds apart through the run, in which 4,564 orders in all took more than 10
milliseconds and none more than 50; its 99.9th percentile is 12 milliseconds.

The bursts have the signature of 4 December. In the worst, the wait on the leading sequencer's queue was over 1
millisecond for about 14,900 messages against none in the 10 seconds before; six of the leading sequencer's WAL
appends took between 10 and 50 milliseconds, and two more between 1 and 10; and the follower sequencer's and follower matching engine's queues
grew after it. **Memory is ruled out for this run:** the kernel's count of threads made to reclaim memory did not
change during the burst, and free memory was the same as in the runs that did not pause. Nothing was logged by the
leading sequencer about its WAL in the burst.

The WAL append is a copy into a segment file mapped into memory (`WalWriter`), with segments of 4 MB prepared
ahead by a helper thread.

**The sequencer's thread waits for the filesystem's journal, while a lease promise is being made durable.** Eight more
runs of the same kind, on 11 December, sampled every thread of the leading sequencer about 5,000 times a second,
reading from `/proc` whether each was blocked in the kernel and in which kernel function. The sixth paused: 446
orders over 10 milliseconds, all in one burst. Through that burst the sequencer's thread on the order path,
`SequencerThread`, was blocked in `do_get_write_access`, where ext4's journal makes a writer wait while the block it
needs is being committed, in waits of up to 10 milliseconds one after another over about 40 milliseconds; and at
the same moments the sequencer's thread that records its lease promises, `seqPromiseRec`, was blocked in
`jbd2_log_wait_commit`, waiting for the journal commit that its own `fsync` had asked for. The two waits start and end
together. In the runs that did not pause the same thread was caught in `do_get_write_access` too, for 1 to 9
milliseconds at a time, up to 20 times in a run.

A lease promise is recorded by writing a small file, calling `fsync` on it, renaming it, and calling `fsync` on its
directory (`LeasePromiseStore::record`). On ext4 each `fsync` makes the filesystem's journal commit. The promise
files of the sequencers, the arbiters and the matching engines, and the matching engines' open-order regions, are on
the same filesystem as the WAL, and during a run that journal commits about nine times a second, every time because
a program asked it to (`/proc/fs/jbd2/<device>/info`: 575 commits in 61 seconds, all requested).

**The wait is the WAL file's modification time being written to the journal, at the first write to each page.** Four
more runs of the same kind, on 11 December, recorded the kernel's stack and the program's stack every time a thread
of the leading sequencer went into an uninterruptible sleep (`perf record -e sched:sched_switch --filter 'prev_state
== 2' -g`, run as root). Runs 3 and 4 paused (1,964 and 5,617 orders over 10 milliseconds; run 4's longest wait on
the order path was 43.6 milliseconds); runs 1 and 2 did not. In every run the order path's thread slept 240 to 280
times, and each sleep was inside `Wal::append`:

| Run | Paused | Modification time written to the journal | Page being moved in memory | Page read from the file |
|---|---|---|---|---|
| 1 | no | 244 | 27 | 7 |
| 3 | yes | 217 | 31 | 5 |
| 4 | yes | 216 | 25 | 3 |

The first of these is this kernel path: a write to a page of the mapped segment that the process has not yet
written faults, ext4 handles the fault in `ext4_page_mkwrite`, which calls `file_update_time`; the inode is then
marked dirty for the journal (`__mark_inode_dirty`, `ext4_dirty_inode`, `jbd2_journal_get_write_access`), and the
thread waits in `bit_wait_io` for the inode's block to finish being written by the journal commit under way, or in
`wait_transaction_locked` for that commit to let new changes in. The filesystem is mounted with `lazytime`, which
keeps time updates out of the journal, and they still reach it here. A likely reason, from the kernel's design and
not confirmed against its source: ext4 keeps a change counter on every inode, `i_version`, a changed modification
time increases it, and a change of `i_version` is journalled at once.

Around each of the longest waits in the paused runs, the sequencer's promise recorder is in `fsync` waiting for the
commit it asked for. The number of sleeps is the same in paused and quiet runs; what differs is how long each lasts,
which is how long the disk takes to finish the commit under way. During a run the WAL's filesystem commits about
nine or ten times a second (about 2,200 commits in a measured run of about 230 seconds), every one asked for by a
program.

**Two changes were tried, each without committing it, and neither removes the waits.**

- *The promise files, the engines' regions and the publishers' WALs moved to the disk the install is on, leaving
  only the sequencers' WALs on the WAL's filesystem.* That filesystem's journal then committed 46 times in a
  measured run instead of about 2,200, but the run was far worse: 923,873 orders over 10 milliseconds and a 99.9th
  percentile of 2.4 seconds. The order path's thread waited up to 1.7 seconds in the other disk's journal, which
  also carries the Quill logs and could not keep up. The sequencer's thread on the order path also writes, once a
  second, the time it last routed to a matching engine (`engine_routed_at`, `EnginePresence::check_absence`), and
  that file had moved with the others.
- *That once-a-second write moved to a thread of its own, nothing else changed.* Eight runs had no order over 10
  milliseconds, against two of thirteen before; the order path's thread still slept about 150 times a run in the
  journal. The recordings above, on the build without this change, show none of the order path's sleeps in that
  write, so eight quiet runs are best read as chance.

**Writing once to every page of a new segment, on the thread that makes it, removes the waits from the order
path.** `WalWriter::create_and_map` does this while the file is still under its temporary name, so no other thread
can have it mapped (BUG-0175). Eight runs of the same kind on 11 December 2026 measured it against the four recorded
runs above, with the same sampler on the leading sequencer:

| | Runs | Runs with orders over 10 ms | Orders over 10 ms in those runs | Samples of the order path's thread waiting in the journal, per run | Its waits over 5 ms, per run |
|---|---|---|---|---|---|
| Before the change | 4 | 2 | 1,964 and 5,617 | 323 to 2,392 | 0 to 42 |
| After the change | 8 | 2 | 216 and 13 | 1 to 49 | 0 or 1 |

The few journal waits left are most likely pages the kernel's background writeback saved before the order path
reached them, which then fault again. Neither burst after the change came from the leading sequencer's journal: in
one, the follower sequencer's queue held messages for over 10 milliseconds, and the leader passes an order on only
once the follower has it; in the other, the leading sequencer's queue grew while its thread was never waiting in
the kernel for more than 1.6 milliseconds. Both are BUG-0332.

The median was 6 to 10 microseconds higher in the first four runs after the change than in the four before, and 25
to 30 higher in the last four, during which a second sampler was also reading the follower sequencer from `/proc`.
Other conditions also differed between the two series, so this is not shown to be a cost of the change; a
comparison of the median would need runs of both builds alternated, with no samplers running.

### The hop is in two populations

In every configuration measured — with kernel isolation and without, with the client pinned and
unpinned, at every spin window including zero — the hop's median is 2.5 to 3.2 microseconds and
its 90th percentile is 19 to 23. One message in ten takes roughly eight times the median.

Nothing tried so far moves that ratio. Correcting the power settings, correcting the core layout,
removing a third of the thread wakeups and isolating the cores each changed the mean, and none of
them changed the shape.

### Why the round trip's median appeared never to move

It appeared fixed at 175 to 180 microseconds under every machine configuration tried. Two
things were behind that, and neither was the venue being insensitive to change.

**With no bucket boundaries between 100 and 250 microseconds, the histogram cannot resolve
anything in the range where the orders are.** Of 12,000 orders, 11,597 fall into that single
bucket 150 microseconds wide. A median drawn from that is not a measurement: it is linear
interpolation across one bucket, which comes out at 176.9 and stays there for almost any
distribution inside it. The configured bounds include boundaries between 100 and 250
microseconds, and with them the same venue reads 185, so a round-trip figure taken with only the
wide bucket understates by roughly 8 microseconds.

**What was left was mostly the idleness charge**, which is the same whatever the boot
parameters are, so changing them could not move it.

At 1200 orders a second the median is 89.6 microseconds. The round trip moves a great deal;
it just does not move in response to anything that was being changed.

### Binary against FIX, end to end

Both gateways driven at identical rates in lockstep by `dashboard_load.py --mode compare`,
31,200 orders each, with both reactors looking for work rather than sleeping:

| | The gateway's own decode | End to end, median | p90 | p99 |
|---|---|---|---|---|
| FIX | 3.78 us | 105.12 us | 146.17 us | 186.29 us |
| Binary | **0.05 us** | **103.29 us** | **132.39 us** | **174.68 us** |

Binary is faster on every measure, and only slightly so at the median: it decodes 76 times
faster and that buys 1.8 microseconds of the round trip. The round trip is dominated by what
the two protocols share -- the sequencer, the matching engine, the log, and the report path --
and the decode is a small part of it. The clearer gain is at the tail, 13.8 microseconds at the
90th percentile and 11.6 at the 99th, which is an argument about consistency rather than speed.

**A comparison at 155 orders a second should not be quoted.** At that rate binary measures
*slower* end to end at the median, by 69 microseconds, despite decoding far faster. That rate is
well inside the range where a core waking from idle dominates every figure, so it compares which
gateway happens to wake more slowly rather than the protocols themselves.

### What it would cost to stop the venue's threads sleeping

Not letting a thread sleep removes the penalty, which is established: with the reactor threads
of the gateway, the sequencer and the matching engine polling for work instead of sleeping on
it, the same load at 100 orders a second gave a round trip of **134.1 microseconds against
194.8**, a saving of 60.

The components' own work is where it shows most plainly. The sequencer's handling of an order
fell from 12.0 microseconds to 0.8, and the matching engine's from 11.3 to 3.2 -- the same code
doing the same work at full speed rather than at 800 MHz.

**Giving each thread a core of its own makes it worse, not better.** The obvious objection to
the above is that a spinning reactor starves the application thread sharing its physical core,
so each thread should have one to itself. Measured, with the same three components and the same
load:

| | threads blocking | threads polling |
|---|---|---|
| a component's two threads share one core | 192.70 us | **111.67 us** |
| each thread on a core of its own | 199.61 us | 146.64 us |

Separating them costs 6.9 microseconds when the threads block and 35.0 when they poll. The
reason is the one above about level-one cache: the reactor and application threads of one
component exchange messages constantly, and separating them puts a cache boundary in the middle
of the hottest exchange the venue has. That costs more than the contention it avoids.

**So the best arrangement is the pairing already deployed, with the threads polling: 111.67
microseconds against 192.70, a reduction of 42 per cent.** The sequencer's own handling of an
order falls from 11.7 microseconds to 0.37.

**Polling the application threads as well buys little for double the cores.** Three
arrangements, same build, same load, same three components:

| what polls | round trip | threads burned |
|---|---|---|
| nothing | 192.12 us | none |
| each component's reactor thread | 111.84 us | 3 |
| its reactor and its application thread | 102.56 us | 6 |

The reactors are where nearly all of it is: they buy 80 microseconds for three threads. Adding
the application threads buys 9 more for another three, and part of that is given straight back
-- the sequencer's handling of the report went from 6.6 microseconds to 17.6, because a
component's two threads share one physical core and both were now spinning on it.

So the arrangement worth having is the reactors polling and the application threads left to
block: 42 per cent, for three of the seven performance cores this machine has for the hot path.

This is also why that figure beats the 134.14 measured with the same polling but every component
ranked for a hot-path core: taking the binary gateway, the publishers and the standby instances
off the hot path was worth another 22 microseconds, because fourteen threads on eight cores
costs the three that matter.

**This is a setting.** `reactor.spin_before_block` in a component's configuration says how long
its reactor keeps looking for work before it sleeps. In every environment it is 50
milliseconds for the components on the order path — both sequencers, the matching engines
while they lead, and the `_a` instance of each gateway — and zero for the rest. The programs are
given the cores they need: a machine with too few of them needs more.

Measured as deployed, with nothing edited by hand:

| | Round trip |
|---|---|
| Every reactor sleeping | 193.53 us |
| The four on the order path looking | **93.13 us** |

That is 52 per cent, for four cores of the seven the hot path has.

**Twenty milliseconds does as well as fifty while orders arrive steadily.** Three runs of each, on 29 December 2026, over the first
three phases of `profiles/trading_day_latency.toml` (175, up to 3,500, and 1,050 orders a second, four binary sessions). Round trips in
microseconds, as the range over the three runs:

| Phase | Median, 50 ms | Median, 20 ms | 99th percentile, 50 ms | 99th percentile, 20 ms |
|---|---|---|---|---|
| Pre-open | 139 to 140 | 139 to 140 | 183 to 187 | 182 to 184 |
| Open auction | 144 to 145 | 143 to 144 | 189 to 190 | 188 |
| Morning steady | 139 to 142 | 140 to 141 | 183 to 186 | 184 to 188 |

No component waits 20 milliseconds for work at these rates, so none slept with either. Below about fifty orders a second the shorter time
would let them sleep, which is why the longer one is used. That quiet case has not been measured.

**Two details decide most of it.** The first is that the loop mostly spins quietly and asks the
kernel only now and then -- a quiet spin costs about 30 nanoseconds and keeps the core just as
awake as a system call does, while a system call costs a thousand times that and disturbs
whatever shares the physical core. A loop that asks the kernel on every iteration makes its own
application thread nearly three times slower, as measured.

The second is that **the standby sequencer has to be looking too**. The primary holds each
report until the standby acknowledges the log record, so a sleeping standby puts its wake-up
cost straight onto the member's critical path: with it asleep that single leg cost 31.59
microseconds, and with it awake, 1.09.

---

See also [trading_day_load.md](trading_day_load.md) for the load profile and what a passing run
does and does not prove, [filesystem_requirements.md](filesystem_requirements.md) for the mount
option the sequencer's log needs, and [cpu_pinning.md](../framework/cpu_pinning.md) for how the
layout is computed and audited.

---

Back to the [documentation contents](../README.md).
