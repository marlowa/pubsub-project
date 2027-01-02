# A Shorter Round Trip {#a_shorter_round_trip}

**A design note. Nothing here is built except where it says so, and the order of work it recommends is not yet agreed.**

An order takes about 141 microseconds from the moment its gateway reads it to the moment the gateway sends the member the answer. This
note says where that time goes, what could shorten it, what each way is worth, and which to try first.

## Where the time goes

Measured on 29 December 2026 on the development machine, with the programs on the order path kept awake, four binary sessions and
1,050 orders a second. The table is the one in [shared_memory_between_programs.md](shared_memory_between_programs.md), with a column
added for how many times a message crosses from one program to another in each stage.

| Stage | Microseconds | Crossings |
|---|---|---|
| Gateway to sequencer | 20 | 1 |
| The leading sequencer waits until the other sequencer holds the record | 44 | 2 |
| Sequencer to matching engine | 24 | 1 |
| Matching engine | 2 | 0 |
| Matching engine to sequencer | 26 | 1 |
| Sequencer handles the report | 1 | 0 |
| Sequencer to gateway | 24 | 1 |
| **Total** | **141** | **6** |

**The six crossings take 138 of the 141 microseconds, about 23 each.** The matching, the checks and the writing of the WAL take the
rest. Making that work faster cannot help much, because so little time goes on it.

**A crossing costs far more than the socket does.** Two bare programs on this machine, each on a core of its own, pass a 400-byte
message there and back in 8.4 microseconds, which is 4.2 for each crossing. Six of those would be 25 microseconds. The venue takes 138.

What the venue does in a crossing, and the bare programs do not:

1. The application thread that has a message to send does not write to the socket. It puts a command on its reactor thread's queue.
2. The reactor thread finds the command, and writes to the socket.
3. In the other program, the reactor thread asks the operating system which connections have something, and reads this one.
4. It puts the message on the application thread's queue.
5. The application thread, which was asleep waiting for its queue, is woken and takes the message.

So a message changes thread four times, counting the two programs together, where the bare exchange has each program read and write on
one thread. The next section measures each step.

Every figure includes the operating system's networking, and the firewall rules that a VPN client leaves loaded on this machine.

## One crossing in its parts {#a_shorter_round_trip_parts}

Measured on 30 December 2026 on the development machine: three runs, each of 48,000 orders from four binary sessions at 1,048 orders a second,
with `perf_run.py`. The figures are means, in microseconds, taken over the middle of each run. The three runs differ from one another by
0.5 at most. In these runs a report reaches its gateway 120 microseconds after the gateway read the order. That is
less than the 141 above, which was measured under a load of another shape, so the two tables are not to be mixed.

| Part | Metric | Sequencer to matching engine | Matching engine to sequencer | Sequencer to gateway |
|---|---|---|---|---|
| The message waits for the sender's reactor thread | `reactor_command_latency_nanoseconds` | 6.4 | 3.2 | 6.4 |
| The sender's reactor thread writes to its sockets | `reactor_send_path_nanoseconds` | 9.5 | 6.3 | 9.5 |
| The receiver's reactor thread reads the message | `reactor_receive_path_nanoseconds` | 3.8 | 3.9 | 3.5 |
| The message waits for the receiver's application thread | `itc_queue_latency_nanoseconds` | 3.7 | 3.3 | 3.4 |
| Sum of the parts | | 23.4 | 16.7 | 22.8 |
| **The whole crossing** | `order_path_elapsed_nanoseconds` | **20.1** | **20.2** | **23.8** |

The parts do not add up exactly, for two known reasons. The receiver can begin to read before the sender's write has returned, so
those two overlap. And each of the first four metrics covers every message its thread handles, not only the ones on this crossing: the
sequencer's figures, for one, are for its commands to the engines and its reports to the gateways together. They
are near enough to show where the time goes:

- **Changing thread, the first and fourth parts, takes 7 to 10 microseconds of a crossing.**
- **The reactor threads' work with the sockets, the second and third parts, takes 10 to 13.** That is more than the 4.2 of the bare exchange. The
  time for a write runs to the end of all the writes the reactor makes in the same pass, and the sequencer sends each command to two
  matching engines, so some messages wait while others are written.

The leading sequencer's wait for the other sequencer, which is two crossings and an append to the WAL, takes 34 microseconds, and
the crossing from the gateway to the sequencer 18.

## What does not change

- **The matching engine never acts on a record the other sequencer does not hold** (principle V5). The 44 microseconds in the table can be
  made shorter by making its two crossings cheaper. They cannot be avoided, or hidden by doing something else meanwhile.
  [Why](shared_memory_between_programs.md) is set out in the shared memory note.
- **Programs can run on different machines.** Sockets stay. The development machine holds the whole venue only because it is one machine
  standing for several, so an idea is judged by what it does for the real layout first.

## The two kinds of crossing in a real venue

In [the layout](../availability/wal_and_ha.md#ha_machine_layout), the leading sequencer and the leading matching engine normally share
a machine, and everything else on the order path is across a network.

| Crossing | In a real venue |
|---|---|
| Gateway to sequencer, and sequencer to gateway | Between machines |
| Sequencer to the other sequencer, and back | Between machines, always |
| Sequencer to matching engine, and back | On one machine, as long as both leaders are there |

**Four of the six crossings are between machines.** An idea that only helps programs on one machine can reach the other two, and no more.

## The ways to shorten it

### 1. Keep the programs awake

**Built.** A thread that sleeps between orders lets its core slow to a seventh of its speed, and that doubled the round trip. The
programs on the order path look for work for 50 milliseconds before they sleep, in every environment.

### 2. Have fewer changes of thread inside each program

The application thread would read its own connections and write to them directly, so that a crossing needs one thread in each program, as
the bare exchange does. It could do that for every connection, or only for the few that carry orders, with the reactor thread keeping the
others.

- **It helps all six crossings**, on one machine and between machines.
- **What it could save** is at most the 7 to 10 microseconds that changing thread takes in each crossing, which over six crossings is 40 to
  60. The application thread would then do the reading and writing itself, so the 10 to 13 microseconds of work with the
  sockets would remain, unless doing it on one thread also makes it cheaper.
- **What it costs.** This is a change to the heart of the library. The reactor thread protects the application thread: it notices
  connections that stop reading, limits what may wait, times the retries, and goes on doing so while the application thread is busy. Each
  of those has to be kept or moved. A long piece of work on the application thread would also delay its reading.
- **What it must not change:** one thread still handles an order in each program, and no lock is added.

A cheaper step in the same direction is to keep both threads and have the application thread look at its queue for a while before
it sleeps, as the reactor thread does. That was measured with an earlier build, and saved 9 microseconds for three more busy
threads; part of the gain was lost because a program's two threads share one physical core.

### What direct sockets and shared memory save {#a_shorter_round_trip_direct_sockets}

Measured on 2 January 2027 on the development machine, with a trial that is not part of the venue. It changes only the two crossings between the leading sequencer and the leading matching engine, and only for commands and their
reports. Three versions are compared:

- **The venue as it is:** the reactor threads write and read the socket.
- **Direct sockets:** the application threads write and read a TCP socket of their own.
- **Shared memory:** the application threads use the [ring buffer](shared_memory_between_programs.md), with 65,536 slots.

**At 1,048 orders a second**, 24,000 orders from four binary sessions, three runs of each version in turn. The figures are in microseconds, each the average of three runs. Those from the metrics are means over 8 seconds
in the middle of each run. The client's are over the whole run.

| | The venue as it is | Direct sockets | Shared memory |
|---|---|---|---|
| The sequencer has numbered the order, until it has sent it to the engine | 33.1 | 36.9 | 36.4 |
| Crossing from the sequencer to the matching engine | 19.7 | 5.4 | 5.2 |
| The matching engine has the order, until it has sent the report | 2.4 | 7.5 | 5.0 |
| Crossing from the matching engine to the sequencer | 20.1 | 3.4 | 2.1 |
| **Sum: the order numbered, until the sequencer has its report** | **75.4** | **53.1** | **48.7** |
| The gateway read the order, until the report reaches the gateway | 117.4 | 94.6 | 90.0 |
| Round trip seen by the client, median | 139.2 | 119.5 | 114.1 |
| Round trip seen by the client, 99th percentile | 179.5 | 156.9 | 153.2 |

**With no limit on the rate**, 80,000 orders, three runs of each version in turn. Each run takes less than a second, so these are less certain than the figures above:

| | The venue as it is | Direct sockets | Shared memory |
|---|---|---|---|
| Orders a second, each run | 129,308, 110,141, 140,807 | 95,409, 81,505, 91,787 | 140,477, 148,336, 137,318 |
| Average | 126,752 | 89,567 | 142,044 |

- **Most of the saving comes from having no change of thread.** Direct sockets save 22 microseconds over the two crossings, and shared memory saves 27.
- **Direct sockets lower the highest rate by about 30%.** Each application thread has to write to the socket itself. The trial writes each message by itself. Writing several at once, as the reactor thread does,
  might win some of this back, and has not been tried.
- **Shared memory does not lower the highest rate.** Its average is higher than that of the venue as it is, but the runs overlap, so this does not show that it is faster.
- **With shared memory the engine's own work on an order takes 5.0 microseconds and not 2.4, because it often has to wake the sequencer.** The application threads of the two programs sleep as soon as they have nothing
  to do: the 50 milliseconds of looking for work before sleeping applies to the reactor threads only. Of 4,000 reports, 2,136 found the sequencer's thread asleep, and of 4,000 commands, 3,125 found the engine's asleep. Averaged over every message,
  the waking takes 2.4 microseconds in the engine and 3.4 in the sequencer. Everything else in sending a message takes 0.35. A ring buffer of 1,024 slots gives the same times as one of 65,536.
- **A thread that reads the memory only when its queue is empty fails under full load.** The queue is never empty then, so the ring buffer filled and the engine could not send. The trial looks at the memory after every 16 messages from the queue.
- **The trial handles no failure.** It has no answer to a lost connection, a slow reader or a catch-up.

### The same with the application threads kept awake {#a_shorter_round_trip_awake}

Measured on 2 January 2027 in the same way, except that the application threads of the leading sequencer and the leading engine look for work for 50 milliseconds before they sleep, in all three versions. Each figure is the average of three runs,
in microseconds except for the last row.

| | The venue as it is | Direct sockets | Shared memory |
|---|---|---|---|
| The sequencer has numbered the order, until it has sent it to the engine | 32.3 | 39.3 | 34.1 |
| Crossing from the sequencer to the matching engine | 14.8 | 1.9 | 0.8 |
| The matching engine has the order, until it has sent the report | 2.5 | 7.6 | 2.8 |
| Crossing from the matching engine to the sequencer | 20.4 | 1.8 | 0.5 |
| **Sum: the order numbered, until the sequencer has its report** | **69.9** | **50.6** | **38.3** |
| The gateway read the order, until the report reaches the gateway | 110.9 | 95.3 | 82.2 |
| Round trip seen by the client, median | 133.0 | 121.4 | 109.5 |
| Round trip seen by the client, 99th percentile | 175.8 | 159.3 | 159.4 |
| Highest rate, orders a second | 108,959 | 79,012 | 115,383 |

- **Shared memory with the threads awake saves 37 microseconds over the two crossings**, compared with the venue as it is with its threads asleep: 38.3 in place of 75.4. The two crossings then take 1.3 between them.
  Of the 38.3, 34.1 is the sequencer's work and its wait for the other sequencer to hold the record, which shared memory cannot shorten.
- **Keeping the threads awake adds nothing to what direct sockets save**, as the gateway and the client see it.
- **The 99th percentile is no better for it:** 159.4 with shared memory and the threads awake, and 153.2 with them asleep.
- **The highest rate is lower with the threads awake, in all three versions**, by 12 to 19%. The runs with the threads awake were made after the others and not in turn with them, so this comparison is less certain than those within one table. The reason
  is not known. Each thread kept awake also uses a processor core all the time.

### 3. Pass messages through shared memory between the sequencer and the matching engine

[The idea, its questions and the failures to work through](shared_memory_between_programs.md) have a document of their own.

- **It helps two of the six crossings**, which take 50 microseconds.
- **What it could save.** If the application threads write and read the memory themselves, all four parts of the crossing go, and what is
  left is the time to write a message to memory and to notice it. That could save most of the 40 microseconds the two crossings take, a third
  of the 120. If the threads at each end stayed as they are, it could save no more than the reactor threads' work with the sockets, 23
  of the 40. **So both halves matter: the memory, and having fewer changes of thread.**
- **What it costs.** A second kind of connection, which has to keep every promise that a socket keeps, and a round trip that grows when the
  two leaders are on different machines.

### 4. Read the network without going through the operating system

This is for the four crossings between machines. A library in the program reads the network card directly, so a message is neither
copied by the operating system nor waits for it. Two ways are of interest:

- **Onload**, for Solarflare cards, now AMD's. It takes over the ordinary socket calls, so a program does not have to be changed or rebuilt.
  Its source is open; the card's own firmware is not, and runs on the card. AMD publishes an average
  of 1.0 microseconds for a 4-byte TCP message with Onload, and 5.1 through the operating system, with its X3522 card. That is the
  seller's own measurement, of a bare exchange, and the paper does not say whether it is one way or there and back.
- **Busy polling in Linux itself** (`SO_BUSY_POLL`). The program asks the card's driver for new messages instead of waiting for an
  interrupt. It needs no special card, only a driver that supports it, and saves less.

- **What it could save** is a few microseconds for each of the four crossings, if the published figures hold for the venue. That is worth
  having once a crossing costs 5 or 10 microseconds. It is a small part of one that costs 23.
- **It cannot be tried here.** On one machine no message reaches a network card. It needs two machines with cards in them.

### 5. Put fewer programs on the path

If the sequencer and the matching engine were one program, two crossings would go, and 50 microseconds with them, with nothing to build
in the way of shared memory. **Not recommended.** They choose their leaders separately, so that when one fails the other goes on; joined, the
loss of either is the loss of both. A matching engine that fails on a command would also take with it the sequencer, whose WAL is what the
venue recovers from. The two are the parts of the venue that have been examined most, by models and by scenarios, and that work would have to be done again.

## Recommended order

1. **Measure one crossing in its parts.** Done: [the figures](#a_shorter_round_trip_parts).
2. **Try fewer changes of thread on one connection**, from the sequencer to the matching engine, in a trial that need not survive a failure. Done: [the figures](#a_shorter_round_trip_direct_sockets).
   It answers the question for all six crossings, and for shared memory as well, because shared memory needs it to be worth building.
3. **Then try shared memory** on that same connection. Done: [the figures](#a_shorter_round_trip_direct_sockets). [The machine layout is checked](../availability/wal_and_ha.md#ha_machine_layout), so the two
   programs can be relied on to share a machine when both leaders are where they start. The difference between trials 2 and 3 is what the memory itself is worth.
4. **Leave the network card until there are two machines to try it on**, and until a crossing is cheap enough for it to matter.

Each trial compares the two builds in turn, at least three runs of each, and is kept only if the median and the 99th percentile both
improve and no component's work gets slower. The trials belong on the branch that is to be made for shared memory.

If trials 2 and 3 do what is hoped, and every crossing came down to about 10 microseconds, the round trip would be about 60. That is a target to
judge the trials by, not a prediction.

## Sources for the network figures

- AMD, [Low latency solutions, EPYC 9005 and Alveo X3](https://www.amd.com/content/dam/amd/en/documents/epyc-technical-docs/white-papers/amd-low-latency-solutions-amd-epyc-9005-amd-alveo-x3.pdf)
- [Onload source code](https://github.com/Xilinx-CNS/onload)
- Linux kernel documentation, [NAPI and busy polling](https://docs.kernel.org/networking/napi.html)

## See Also

- [Shared Memory Between Programs on One Machine](shared_memory_between_programs.md)
- [Latency findings](../operations/latency_findings.md)
- [Reactor](reactor.md) and [Threading](threading.md)
