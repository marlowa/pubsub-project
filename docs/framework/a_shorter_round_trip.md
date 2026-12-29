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
one thread. Steps 1 and 2 have been measured at 4 to 13 microseconds, and steps 4 and 5 at 2 to 4
([latency_findings.md](../operations/latency_findings.md), "Most of the transport cost is the hand-off out of a component, not the
socket"). Those figures were taken with an earlier build and at 100 orders a second, so they show the size of the matter and do
not add up to the table above.

Every figure includes the operating system's networking, and the firewall rules that a VPN client leaves loaded on this machine.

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
- **What it could save** is some part of the gap between 23 microseconds and 4.2, six times over. If it saved 5 microseconds from
  each crossing, that would be 30; if 10, it would be 60. Which is nearer is not known, and is what a trial is for.
- **What it costs.** This is a change to the heart of the library. The reactor thread protects the application thread: it notices
  connections that stop reading, limits what may wait, times the retries, and goes on doing so while the application thread is busy. Each
  of those has to be kept or moved. A long piece of work on the application thread would also delay its reading.
- **What it must not change:** one thread still handles an order in each program, and no lock is added.

A cheaper step in the same direction is to keep both threads and have the application thread look at its queue for a while before
it sleeps, as the reactor thread does. That was measured with an earlier build, and saved 9 microseconds for three more busy
threads; part of the gain was lost because a program's two threads share one physical core.

### 3. Pass messages through shared memory between the sequencer and the matching engine

[The idea, its questions and the failures to work through](shared_memory_between_programs.md) have a document of their own.

- **It helps two of the six crossings**, which take 50 microseconds.
- **What it could save.** At most the socket's part of the two crossings, about 8 microseconds, if the threads at each end stay as they
  are. If the application threads read and wrote the memory themselves, without their reactor threads, it could save most of the 50, and
  about 35 is a reasonable guess. **So most of what shared memory promises comes from having fewer changes of thread, not from the memory.**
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

1. **Measure one crossing in its parts**, with the present build at 1,050 orders a second: from the application thread to its reactor, to the
   socket, across, to the other reactor, and to the other application thread. The parts must add up to the 23 microseconds. Every estimate
   above rests on older measurements, and this replaces them. It is small, and changes no behaviour.
2. **Try fewer changes of thread on one connection**, from the sequencer to the matching engine, in a trial that need not survive a failure.
   It answers the question for all six crossings, and for shared memory as well, because shared memory needs it to be worth building.
3. **Then try shared memory** on that same connection. [The machine layout is checked](../availability/wal_and_ha.md#ha_machine_layout), so the two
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
