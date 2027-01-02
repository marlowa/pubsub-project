# TLA+ models of the framework's lock-free structures {#framework_tla_findings}

The framework's allocators and queues are used by several threads at once without locks. Tests and
ThreadSanitizer find a fault in such code only when a run happens to reach the interleaving that shows
it, and ThreadSanitizer cannot check the pool allocator's lock-free path at all
([allocators.md](../allocators.md), "Build Paths"). The structures here are therefore also specified in
TLA+ and checked with its model checker, TLC, which explores every interleaving of the threads' steps
within stated bounds. This is the work of [BUG-0162](../../bug_list.md#bug_0162).

Each specification names the code it describes, and must be kept in step with it.

## What a model checks, and what it does not

Each step a thread takes in the code, such as an atomic exchange or a read of a flag, is one step of the
specification, so TLC tries every order in which the threads' steps can happen. A property is a
statement that must be true in every state reached, such as "no thread touches a slab after it has been
destroyed". When a property fails, TLC prints the shortest sequence of steps that breaks it.

A model checks the algorithm, not the C++. It assumes every thread sees every write in a single order,
so it does not check whether each memory ordering given to a C++ atomic is strong enough. For the free
list's head that was checked by hand, against the processors' guarantees and the compiled code
([section 3](#free_list_memory_order)). It checks only within its bounds: a fault that needs more
slabs or chunks than the bounds allow is not found.

A model that finds nothing proves nothing until it has been shown able to fail. Every property below
has been made to fail by a deliberate change to a copy of the specification, and each specification
that models a fault the code once had, or a rule the code depends on, has a second configuration in
which TLC must find that fault.

## How to run

TLC is in `tla2tools.jar`, from the TLA+ project's releases at
<https://github.com/tlaplus/tlaplus/releases>; the Rocky 8 Dockerfile installs version 1.8.0 in
`/opt/tla2tools-1.8.0`. From this directory:

```
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config SlabReclaim.cfg SlabReclaim.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config SlabReclaimBeforeBug0157.cfg SlabReclaim.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config QueueOfEmptySlabs.cfg QueueOfEmptySlabs.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config QueueOfEmptySlabsNoKeepBack.cfg QueueOfEmptySlabs.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolFreeList.cfg PoolFreeList.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolFreeListNoCounter.cfg PoolFreeList.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolFreeValidation.cfg PoolFreeList.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config FollowerHandOver.cfg FollowerHandOver.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config FollowerHandOverNoCompare.cfg FollowerHandOver.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolChain.cfg PoolChain.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolChainTwoNodes.cfg PoolChain.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolChainHandOutBeforeLink.cfg PoolChain.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolChainPlainStore.cfg PoolChain.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config PoolChainBeyondNeed.cfg PoolChain.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBuffer.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferNoCompareAndSwap.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferNoRoomCheck.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferMarkFirst.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferMarkWithoutPosition.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferMarksAmongMessages.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferStopAtClose.cfg RingBuffer.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSleep.cfg RingBufferSleep.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSleepNoSecondLook.cfg RingBufferSleep.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSleepWritesSeenLate.cfg RingBufferSleep.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSleepCloseUnsignalled.cfg RingBufferSleep.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversary.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryWokenForNothing.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryNoSecondLook.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryWritesSeenLate.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryMarkSeenEarly.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryDamage.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryDamageTwoWriters.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryDamageNoHeaderCheck.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryDamageOwnPositionNotChecked.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryDamageNoTimeLimit.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryDamageNeverWakesByItself.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryWriterStops.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferAdversaryWriterStopsNotPublished.cfg RingBufferAdversary.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnect.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnectShareWhenTold.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnectReleaseAtClose.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnectSameMemory.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnectReadsBoth.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnectDamage.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferReconnectDamageSteppedOver.cfg RingBufferReconnect.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamage.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamageNoHeaderCheck.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamageNoCheckAfterCopy.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamagePositionShared.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamageNoTimeLimit.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamageOwnPositionNotChecked.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferDamageTwice.cfg RingBufferDamage.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferBothWays.cfg RingBufferBothWays.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferBothWaysSequencerWaits.cfg RingBufferBothWays.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferBothWaysTooSmall.cfg RingBufferBothWays.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSetUp.cfg RingBufferSetUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSetUpOffersTooSoon.cfg RingBufferSetUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSetUpOwnAnswerOnly.cfg RingBufferSetUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSetUpStopsAtClose.cfg RingBufferSetUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSetUpKeepsMemory.cfg RingBufferSetUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferSetUpNoTimeLimit.cfg RingBufferSetUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferGiveUp.cfg RingBufferGiveUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferGiveUpOnlyFinderCounts.cfg RingBufferGiveUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferGiveUpCountsTwice.cfg RingBufferGiveUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferGiveUpConnectsTooSoon.cfg RingBufferGiveUp.tla
mkdir -p states && java -Djava.io.tmpdir=states -cp tla2tools.jar tlc2.TLC -deadlock -workers auto -config RingBufferGiveUpRemembersAfterRestart.cfg RingBufferGiveUp.tla
```

The install step runs every configuration in this directory, through `scripts/check_tla_models.py`, and fails unless each gives the
result recorded below: the number of distinct states for one that holds, and the property broken for one made to fail. It does not
repeat one whose files have not changed since it last passed. To run them all again, run
`python3 scripts/check_tla_models.py --output-dir build/tla_models --again` from the repository root, with
`--only PoolFreeList`, for example, for one of them. Pass `--jar path/to/tla2tools.jar` if the jar is not available
through `TLA2TOOLS_JAR` or `THIRDPARTY_DIR`.

`-deadlock` turns off TLC's check that some step is always possible: the specifications stop when their
bounds are used up, which is not a fault. TLC writes its working files under `states/` beside the
specification unless given `-metadir`; `.gitignore` here keeps them out of the repository.

## 1. Giving back an empty slab: SlabReclaim.tla

**The code.** `SlabAllocator` and `ExpandableSlabAllocator`. One thread, the owner, allocates chunks
from its current slab and makes a new slab current when that one is full. Any thread may free a chunk.
A slab that is no longer current and has no chunk outstanding is put on a queue, and the owner destroys
it when it next allocates. The count in each slab holds the chunks outstanding plus one held by the
owner while the slab is current, and whichever thread takes the count to zero puts the slab on the
queue ([allocators.md](../allocators.md), "SlabAllocator").

**The properties.**

| Property | Meaning |
|---|---|
| `NoUseAfterFree` | No thread touches a slab, its count, its flags or its queue node after the owner has destroyed it |
| `CurrentNeverDestroyed` | The owner never destroys its current slab |
| `QueuedAtMostOnce` | No slab is put on the queue twice, which would have the owner destroy it twice |
| `DestroyedOnlyWhenEmpty` | No slab is destroyed while a chunk from it is still held |
| `NothingLost` | Once every chunk is freed and the owner has drained the queue, every slab but the current one has been destroyed or is the one kept back |

**The design before BUG-0157** is the same specification with `Design = "before_bug_0157"`: the count
holds only the chunks outstanding, and a thread that takes it to zero reads whether the slab is current
and then claims, with a compare-and-exchange, the right to put it on the queue, as the owner does when it
moves to a new slab. TLC finds `NoUseAfterFree` violated, in 32 states, which are the fault
[BUG-0157](../../bug_list.md#bug_0157) describes:

1. A thread frees slab 1's only chunk and takes the count to zero while slab 1 is still current, and is
   held up before it reads whether the slab is current.
2. The owner moves to slab 2: it clears slab 1's flag, reads the count as zero, claims slab 1, and puts
   it on the queue.
3. The owner drains the queue twice: the first drain takes slab 1 and keeps it back; the second takes
   slab 2, which had become empty meanwhile, and destroys slab 1.
4. The held-up thread reads slab 1's flag, in memory that has been destroyed.

**The design now** (`SlabReclaim.cfg`): every property holds. With one chunk to a slab, so that every
allocation after the first moves to a new slab, the bounds and results are:

| Chunks | Slabs | Chunks to a slab | Distinct states | Time on 16 workers | Result |
|---|---|---|---|---|---|
| 7 | 7 | 1 | 1,140,536 | 3 s | holds (the configuration as committed) |
| 8 | 8 | 1 | 10,358,112 | 23 s | holds |
| 10 | 6 | 2 | 681,695 | 3 s | holds |
| 9 | 9 | 3 | 37,368 | 2 s | holds |

**Made to fail.** Each change below was made to a copy of the specification, with the design now:

| Change | Property TLC found violated |
|---|---|
| The owner puts the slab on the queue whenever it gives up its hold | `QueuedAtMostOnce` |
| The owner never puts the slab on the queue | `NothingLost` |
| A freeing thread puts the slab on the queue when it takes the count to one, not zero | `QueuedAtMostOnce`; checked alone, also `NoUseAfterFree`, `DestroyedOnlyWhenEmpty` and `CurrentNeverDestroyed` |
| A new slab starts without the owner's hold | `QueuedAtMostOnce`; checked alone, also `CurrentNeverDestroyed` and `NoUseAfterFree` |
| The owner destroys the last slab it takes at once, instead of keeping it back | none: this specification treats each use of the queue as one step, and the reason for keeping it back lies inside the queue, which section 2 checks |

## 2. The queue of empty slabs: QueueOfEmptySlabs.tla

**The code.** `EmptySlabQueue` and `ExpandableSlabAllocator::drain_empty_slab_queue`. The queue is a
linked list whose nodes are inside the slabs. A thread puts a node on it in three steps: it clears the
node's link, swaps the node into the queue's tail with one atomic exchange, and sets the link of the
node that was the tail before. The owner takes nodes from the head; the node it took last stays in use
as the head. So the owner keeps back the slab it took last until a later drain has taken another
([allocators.md](../allocators.md), "Deferred Reclamation").

**The properties.**

| Property | Meaning |
|---|---|
| `NoUseAfterFree` | No node is read or written after its slab has been destroyed |
| `TakenAtMostOnce` | No slab is taken off the queue twice |
| `NothingLost` | When the owner finds the queue empty and no thread is part way through putting a node on it, every node put on the queue has been taken |

**Without keeping the last slab back** (`QueueOfEmptySlabsNoKeepBack.cfg`): TLC finds `NoUseAfterFree`
violated, in 11 states. A thread puts slab 1's node on the queue; the owner takes it, so that it becomes
the head, and destroys slab 1 at once; at its next drain the owner reads the head's link, inside the
destroyed slab 1.

**As the code is** (`QueueOfEmptySlabs.cfg`): every property holds. Each slab's node is put on the queue
once, by a process of its own, interleaved in every way with the owner and the other processes.

| Slabs | Distinct states | Time on 16 workers | Result |
|---|---|---|---|
| 5 | 170,289 | 1 s | holds (the configuration as committed) |
| 6 | 2,217,753 | 4 s | holds |

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| The owner destroys every slab it takes at once | `NoUseAfterFree` (the second configuration) |
| The exchange does not move the tail, so two threads can link to the same earlier node | `NothingLost` |
| Taking a node does not move the head | `TakenAtMostOnce` |

## 3. The pool's free list: PoolFreeList.tla {#pool_free_list}

**The code.** `FixedSizeMemoryPool`, on the lock-free path the venue runs, which neither ThreadSanitizer
nor Valgrind can check, because neither can follow a 16-byte compare-and-exchange. The free slots form a
stack linked through each slot's `free_next`. The head is a pointer and a counter in one 16-byte word,
changed only by a 16-byte compare-and-exchange, and every change adds one to the counter. To take a slot,
a thread reads the head, reads the top slot's `free_next`, and exchanges the head for that; to give one
back, it reads the head, sets the slot's `free_next` to it, and exchanges the head for the slot. A failed
exchange starts again ([allocators.md](../allocators.md), "Treiber Stack Free List").

The counter is what stops the fault known as ABA: a thread reads the head as slot A, with slot B after it,
and is held up while others take A, take B and give A back. Its exchange then sees A at the head again,
and without the counter it would succeed and make B the head, although B is in use.

The C++ implementation reads the head with inline SSE `movdqa` assembly. The specification treats
that read as one atomic observation, but TLC does not verify the instruction's behaviour, compiler
output or C++ memory-order rules. A slot's `free_next` remains addressable because slots are not freed
while the pool exists.

`PoolFreeList.cfg` checks the free-list algorithm with valid push requests. The public
`ExpandablePoolAllocator::deallocate()` checks the pointer against its pool chain and atomically
changes `is_constructed` from 1 to 0 before calling the fixed pool's push. `PoolFreeValidation.cfg`
models those checks before the push: null pointers are rejected, pointers outside the pool or not
aligned to a slot are rejected, and a request for a slot that is not currently allocated is rejected.
The check and claim are one model action, representing the atomic compare-and-exchange on
`is_constructed`; this ensures that concurrent requests to free the same still-free slot cannot both
reach the free list. The model permits a different thread to free an allocated slot, as the allocator
does. TLC checks the same free-list invariants while exploring these accepted and rejected requests.

The model represents pointers by slot addresses. It cannot distinguish an old pointer from a newly
allocated object if the same slot address has been reused. A stale pointer used after that reuse names
the current object at that address, and the allocator's `is_constructed` check cannot identify the
pointer's earlier allocation. This model also does not claim that callers can bypass the checks in
`ExpandablePoolAllocator` and safely call `FixedSizeMemoryPool::deallocate()` with an invalid or
already-freed pointer; that lower-level operation requires a valid allocated slot.

**The properties.**

| Property | Meaning |
|---|---|
| `NeverTakenTwice` | No slot is taken while another thread holds it |
| `FreeListSound` | The free list never runs in a circle, and never contains a slot a thread holds |
| `NothingLost` | In every state, every slot is on the free list or held, including a slot part way through being returned |

**Without the counter** (`PoolFreeListNoCounter.cfg`, two threads): TLC finds `FreeListSound` violated,
in 17 states, which are the ABA fault. Thread 2 reads the head as slot 1 with slot 2 after it, and is
held up. Thread 1 takes slot 1, takes slot 2, and gives slot 1 back. Thread 2's exchange sees slot 1 at
the head, succeeds, and makes slot 2 the head while thread 1 holds it.

**As the code is** (`PoolFreeList.cfg`): every property holds in the checked finite model. The model
uses an unbounded counter and `CounterBound` excludes states whose head counter exceeds `MaxCounter`.
This lets TLC check the tagged algorithm without adding a wraparound at the model's small bound.
The model leaves out the theoretical `std::uint64_t` wraparound on practical grounds: it requires
`2^64` successful changes to the same head. At a continuous rate of one successful change per cycle
on a hypothetical 6 GHz processor, that would take about 97 years. A real successful change also
requires a 128-bit compare-and-swap on the shared head, so the comparison rate is deliberately
generous. This is a practical assumption about the allocator's operating lifetime, not a proof that
the counter cannot wrap.

| Slots | Threads | Most slots one thread holds | `MaxCounter` | Distinct states | Time on 16 workers | Result |
|---|---|---|---|---|---|---|
| 3 | 3 | 2 | 7 | 13,654,140 | 24 s | holds (the configuration as committed) |
| 3 | 3 | 2 | 10 | 100,146,444 | 194 s | holds |
| 3 | 2 | 2 | 14 | 1,207,007 | 3 s | holds |

**Allocator free-request validation** (`PoolFreeValidation.cfg`, two threads and two slots): TLC
checks the same invariants while exploring null pointers, non-pool pointers, requests for slots that
are not allocated, and valid frees. The valid request may come from a thread other than the one that
allocated the slot. All properties hold across 105,256 distinct states.

### What the C++ relies on beyond the model {#free_list_memory_order}

The model assumes that the head is read in one piece, and that a thread sees writes in the order they were made. The code reads the
head with one 16-byte instruction, `movdqa`, and changes it with `lock cmpxchg16b`. What follows was established on 29 December 2026 by
comparing what the free list needs with what the processors guarantee, and by reading the compiled code. It holds for x86-64 only.

**The head is read in one piece.** Intel's manual says that a processor with AVX carries out a 16-byte `movdqa` from an aligned address atomically,
and AMD's (volume 2, section 7.3.2) says the same of aligned 16-byte loads and stores from ordinary memory. The head is aligned to 16 bytes, and
every server processor that Intel and AMD have made for over ten years has AVX. GCC's own library relies on the same guarantee, for processors of
both makers (`libatomic/config/x86/init.c`; the two makers' wording is quoted in
[GCC's bug 104688](https://gcc.gnu.org/bugzilla/show_bug.cgi?id=104688)).

**The free list would still be correct without that.** Suppose the pointer and the counter were read at two different moments. The exchange
succeeds only if both halves are what the head holds at that moment. Every change adds one to the counter, so if the counter
read is still the head's, the head has not changed since the counter was read. If the counter was read first, the pointer, read after it, belongs with it. If
the pointer was read first, the exchange has compared it with the head, and found it the same. In both cases `free_next` is read after both halves. A wrong
pair makes the exchange fail and the thread try again, and the pointer in it still points to a slot of this pool, or to nothing.

**The writes are seen in the order they were made.** An x86-64 processor does not move a load before an earlier load, or a store before an
earlier store, and an instruction with `lock` is a barrier to both. So:

| What is needed | What gives it |
|---|---|
| A thread taking a slot reads the slot's `free_next` after the head | Both are loads, kept in order by the processor |
| It reads the value written when the slot was pushed | The pusher writes `free_next`, then exchanges the head with `lock` |
| It sees everything the slot's last user wrote | Those writes come before the pusher's `lock`, and its own use of the slot after its own `lock` |

**The compiler keeps the same order.** It may not move other memory accesses across the assembly, which declares that it touches memory, nor across
`__sync_bool_compare_and_swap`, which is a full barrier. In the optimised library, built with GCC, `pop_slot_from_free_list` is: `movdqa` from the head; a test
for nothing; one load of `free_next`; `lock cmpxchg16b` on the head; and, if that failed, back to the `movdqa`. `push_slot_to_free_list` is:
`movdqa` from the head; one store to `free_next`; `lock cmpxchg16b`; and back to the `movdqa` if it failed.

**On another kind of processor none of this holds**, and the code would not compile there, because the assembly is for x86-64.

### What the results do and do not cover

These results apply only to the listed numbers of slots, threads, held slots and counter bounds.
`PoolFreeValidation.cfg` explores invalid and already-free requests at the allocator boundary.
All models treat the inline x86-64 `movdqa` read of the aligned 128-bit head as one atomic
observation. TLC does not verify the compiler output, instruction behaviour or C++ memory-ordering
rules, which the section above does by other means. The models also do not check progress: retries may continue indefinitely, and the
implementation's bounded retries for an apparently empty list are not modelled.

**Made to fail.** With two threads:

| Change | Property TLC found violated |
|---|---|
| The exchange compares only the pointer | `FreeListSound` (the second configuration) |
| A slot given back is linked to itself instead of to the head read | `FreeListSound` |
| Giving a slot back succeeds whether or not the head still matches | `FreeListSound` |
| Taking a slot succeeds whether or not the head still matches | checked alone, `NeverTakenTwice` |
| Taking a slot sets the head to nothing instead of the next slot | `NothingLost` |

## 4. Handing a follower over to new records: FollowerHandOver.tla

**The code.** `WalReadingThread` and `WalFollowerService`, as designed in
[following_the_wal.md](../../availability/following_the_wal.md), section 3.4. A follower of a WAL is
caught up by the reading thread and then handed over to the thread that owns the WAL, which sends it each
new record from then on. The owning thread releases records one at a time, and a follower may be sent a
record only once it is released. The reading thread reads the limit, sends every record up to it, and
reports the position it reached; the owning thread hands the follower over only if that position still
equals the limit, and otherwise tells the reading thread to carry on. Every send from either thread goes
on one queue into the reactor, in order. Each serving has a number, and a report from an earlier serving
is ignored. The follower's connection may be lost, after which sends queued for it are dropped, the
reading thread is told to stop, and the follower asks again from the last record it holds.

**The properties.**

| Property | Meaning |
|---|---|
| `NoGapNoRepeat` | On each connection, the follower is sent every record exactly once and in order |
| `NeverAboveLimit` | Nothing is queued for the follower that has not been released |
| `NothingMissedAtHandOver` | Once the follower is handed over and every queued send has gone out, it holds every record released |

**Handing over on any report** (`FollowerHandOverNoCompare.cfg`): TLC finds `NothingMissedAtHandOver`
violated, in 8 states. The reading thread reads the limit as record 1; the owning thread releases record 2,
and sends it nothing, because the follower is still being caught up; the reading thread reports that it
reached record 1; the owning thread hands the follower over, and record 2 is never sent.

**As designed** (`FollowerHandOver.cfg`): every property holds. The reading thread here reads the limit once,
at the start of each round, as section 3.4 of the design has it. The code once read it at every batch
instead, which this specification does not allow, and which kept a follower that was slower than the records
being released from ever being handed over; it was found by measurement and fixed
([BUG-0168](../../bug_list.md#bug_0168)).

| Records | Follower holds at the start | Connections lost | Distinct states | Time on 16 workers | Result |
|---|---|---|---|---|---|
| 7 | none | up to 2 | 255,528 | 1 s | holds (the configuration as committed) |
| 8 | record 1 | up to 2 | 255,654 | 1 s | holds |
| 9 | none | up to 3 | 5,272,145 | 7 s | holds |

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| The follower is handed over on any report | `NothingMissedAtHandOver` (the second configuration) |
| A report from an earlier serving is acted on | `NothingMissedAtHandOver` |
| The owning thread sends new records while the follower is still being caught up | `NoGapNoRepeat` |
| The reading thread reports before it has queued its last record | `NothingMissedAtHandOver` |
| The reading thread reads one record past the limit | checked alone, `NeverAboveLimit` |

---

## 5. Adding a pool without a lock: PoolChain.tla

**The code.** `ExpandablePoolAllocator`, as designed in
[pools_that_grow_without_a_lock.md](../pools_that_grow_without_a_lock.md), section 5, to show that the lock can be
removed from adding a pool before the code is written. Producers take nodes from a chain of pools, the current pool
first. When it is full, a producer walks the chain from its head one link at a time, trying each pool; when every pool
is full, it makes a pool and links it by a compare-and-swap of the last pool's link from null. A producer that finds
another producer linked first walks on to the end of the chain and tries again, so that every pool it makes is linked, and it takes a node
only once its pool is linked. One consumer frees nodes, walking the chain one link at a time to find each node's pool,
while producers add pools. Each pool's own free list is one atomic step here; `PoolFreeList.tla` checks it.

**The properties.**

| Property | Meaning |
|---|---|
| `ChainAcyclic` | The chain from its head never meets a pool twice |
| `LinkedAtMostOnce` | No pool is the link of two pools, and none links back to the head |
| `EveryNodeInTheChain` | Every node handed out and not yet freed belongs to a pool in the chain |
| `NeverLost` | The consumer always finds the pool of a node it frees |
| `NeverTakenTwice` | No node is handed out while handed out already, or both free and handed out |
| `NoPoolLost` | Every pool made is in the chain, or is still being linked by the producer that made it |
| `PoolsBounded` | The nodes in all the pools made never exceed one pool's worth, plus the most nodes ever in use at once, plus one pool's worth for each producer |

**As designed** (`PoolChain.cfg`, `PoolChainTwoNodes.cfg`): every property holds.

| Producers | Pools | Nodes in a pool | Nodes waiting at most | Distinct states | Depth | Time on 32 workers | Result |
|---|---|---|---|---|---|---|---|
| 3 | 4 | 1 | 3 | 25,489,848 | 76 | 2 min 19 s | holds (`PoolChain.cfg`) |
| 3 | 3 | 2 | 4 | 16,538,971 | 69 | 1 min 29 s | holds (`PoolChainTwoNodes.cfg`) |

The state counts include the most nodes ever in use at once, which `PoolsBounded` needs; without it, the same
configurations have 11,711,383 and 5,067,730 distinct states, and every other property holds there too.

**Producers arriving at once.** Two producers that find the chain full at the same moment each make a pool and link
it, so more pools can be added than the nodes in use needed. That is not a fault: both pools are linked and used, and
`PoolsBounded` holds, so the extra memory is at most one pool for each producer. The tighter claim that no pool is
added beyond need, `NoPoolBeyondNeed`, is checked in `PoolChainBeyondNeed.cfg` only to show how it happens: TLC breaks
it in 536 states. One node is in use; producers p1 and p2 each find the only pool full, and each makes a pool, so that
three pools exist where two would serve.

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| A producer hands out a node from its new pool before linking the pool (`PoolChainHandOutBeforeLink.cfg`) | `EveryNodeInTheChain`, in 259 states: a producer takes the first pool's only node, makes a second pool and hands out its node while no pool is linked to the first |
| A producer links its pool by a plain store rather than a compare-and-swap (`PoolChainPlainStore.cfg`) | `NoPoolLost`, in 934 states: two producers each make a pool, and the second store overwrites the first, cutting its pool out of the chain |

---

Back to [the framework](../README.md).

---

## 6. A ring buffer in memory shared by two programs: RingBuffer.tla {#ring_buffer}

**The code.** `SharedRingBufferWriter.hpp`, `SharedRingBufferReader.hpp`, `SharedRingBufferSenderPart.hpp` and `SharedRingBufferReaderPart.hpp`. The design is in [shared_memory_between_programs.md](../shared_memory_between_programs.md): one thread at a time of one program
sends messages to one thread of another through a ring buffer in memory that both can see, and may hand the sending over to another thread between two messages. The writer reserves room, copies its
message in, and last of all marks it complete. The sending program may die at any step.

**The properties.**

| Property | Meaning |
|---|---|
| `ReceivedInOrderAndWhole` | Each message received is whole, and is the next in the order the room was reserved: none is lost, repeated, mixed with another, or read before it was complete |
| `NothingCompleteLeftBehind` | A reader told that the connection has closed still receives every message that was complete at that moment, up to the first that was not |

**As designed** (`RingBuffer.cfg`): every property holds.

| Slots | Threads that take turns to write | Messages from each | Slots a message takes | Distinct states | Result |
|---|---|---|---|---|---|
| 3 | 2 | 3 | 1 or 2 | 307,084 | holds (the configuration as committed) |
| 4 | 2 | 4 | 1 or 2 | 6,120,788 | holds |
| 5 | 2 | 3 | 1 to 3 | 4,100,962 | holds |

In the committed configuration all six messages can be received, over ten slots or more, so the ring buffer is gone round at least three times.

**Made to fail**, each by a configuration of its own:

| Change | Configuration | Property TLC found violated |
|---|---|---|
| Two threads write at once | `RingBufferTwoWriteAtOnce.cfg` | `ReceivedInOrderAndWhole` |
| A writer does not look whether there is room | `RingBufferNoRoomCheck.cfg` | `ReceivedInOrderAndWhole` |
| A message is marked complete before it is copied in | `RingBufferMarkFirst.cfg` | `ReceivedInOrderAndWhole` |
| A mark says only "complete", and not for which position | `RingBufferMarkWithoutPosition.cfg` | `ReceivedInOrderAndWhole` |
| The marks are kept among the messages' bytes | `RingBufferMarksAmongMessages.cfg` | `ReceivedInOrderAndWhole` |
| The reader stops as soon as it is told of the close | `RingBufferStopAtClose.cfg` | `NothingCompleteLeftBehind` |

---

## 7. Sleeping and waking at the ends of the ring buffer: RingBufferSleep.tla {#ring_buffer_sleep}

**The code.** `SharedRingBufferWriter.hpp`, `SharedRingBufferReader.hpp`, `SharedRingBufferSenderPart.hpp` and `SharedRingBufferReaderPart.hpp`. The design is the one of section 6. A thread about to sleep sets a flag, looks once more, and sleeps only if there is still nothing for
it to do. The other end looks at the flag after each message, and signals. Each program can only read what the other writes, so a flag is
cleared by the thread that set it. The sleeping thread's wake-up once a second is left out, so the result does not depend on it.

**Writes that are seen late.** A processor may let a thread read before its own earlier write can be seen by others. This specification can give
each thread a store buffer that does that, as x86 processors have, so that here TLC checks why the strongest ordering is needed. It does not cover
processors that also reorder one write with another, and it does not check that the C++ asks for the ordering.

**The properties.**

| Property | Meaning |
|---|---|
| `NeverTooMany` | No more messages are in the ring buffer than it has room for |
| `ReaderNeverForgotten` | The reader is not asleep, unsignalled, with a message waiting, unless a writer is about to look at its flag |
| `WriterNeverForgotten` | The writer is not asleep, unsignalled, while the reader is asleep too |
| `NothingLeftBehind` | A reader that has stopped because the other program died has taken every message completed before |
| `EveryMessageTaken` | Every message sent is taken in the end, unless a program dies |
| `DeathIsNoticed` | When a program dies, every thread of the other stops in the end |

**As designed** (`RingBufferSleep.cfg`): every property holds.

| Writers | Messages the ring buffer holds | Messages from each writer | Distinct states | Result |
|---|---|---|---|---|
| 1 | 2 | 6 | 9,258 | holds (the configuration as committed) |
| 1 | 4 | 20 | 59,202 | holds |

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| A thread sleeps without looking again (`RingBufferSleepNoSecondLook.cfg`) | `ReaderNeverForgotten`; each checked alone, `WriterNeverForgotten` and `EveryMessageTaken` |
| A thread looks before its own write can be seen (`RingBufferSleepWritesSeenLate.cfg`) | `ReaderNeverForgotten`; each checked alone, `WriterNeverForgotten` and `EveryMessageTaken` |
| The close is put on a thread's queue without signalling it (`RingBufferSleepCloseUnsignalled.cfg`) | `DeathIsNoticed` |

---

## 8. Everything that can go wrong at once: RingBufferAdversary.tla {#ring_buffer_adversary}

**The code.** `SharedRingBufferWriter.hpp`, `SharedRingBufferReader.hpp`, `SharedRingBufferSenderPart.hpp` and `SharedRingBufferReaderPart.hpp`. Section 6 has no sleeping and no delayed writes, and section 7 counts messages without saying which they are. This specification has both, for messages of
one slot. Any thread may be held up for ever between two steps, the writing may be handed over from one thread to another between any two messages, writes may be seen late, threads may be woken for no reason,
either program may die at any step, and a writer that may not wait closes the connection when the ring buffer is full.
In the configurations whose names contain `Damage`, one value in the memory may also be overwritten with any other at any step: a mark, the position in a header, the content of a message, the published reserved position, the reader's position, or a flag.
In those whose names contain `WriterStops`, a writer may stop for ever at any step while its program goes on. Of the two threads that write, one waits for room and one does not, as in the sequencer.

**The properties.** `InOrderAndWhole`, `NothingCompleteLeftBehind`, `ReaderNeverForgotten` and `WriterNeverForgotten` mean what they mean in sections 6 and 7. `EveryMessageTaken`: every message is taken in the end,
unless the connection ends. `EndIsNoticed`: when it ends, every thread still running stops.
`NeverClosedForNothing`: a connection is closed as damaged only when there has been damage.

**As designed:** every property holds.

| Configuration | Messages from each writer | Distinct states | Result |
|---|---|---|---|
| `RingBufferAdversary.cfg` | 2 | 256,085 | holds |
| `RingBufferAdversaryWokenForNothing.cfg`, which leaves out the two properties about the end | 2 | 262,797 | holds |
| `RingBufferAdversaryDamage.cfg`, with one thread writing | 3 | 280,103 | holds |
| `RingBufferAdversaryDamageTakingTurns.cfg` | 1 | 360,348 | holds |
| `RingBufferAdversaryWriterStops.cfg`, with one slot, so that the ring buffer is often full | 1 | 29,151 | holds |
| The same, handed over at most once by a thread with more to send | 2 | 99,656 | holds |

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| A thread sleeps without looking again (`RingBufferAdversaryNoSecondLook.cfg`) | `ReaderNeverForgotten` |
| A thread looks before its own write can be seen (`RingBufferAdversaryWritesSeenLate.cfg`) | `ReaderNeverForgotten` |
| A mark may be seen before the message it marks (`RingBufferAdversaryMarkSeenEarly.cfg`) | `NeverClosedForNothing`: the check on the header refuses the message, and closes a healthy connection |
| Two threads write at once (`RingBufferAdversaryTwoWriteAtOnce.cfg`) | `InOrderAndWhole` |
| The position and length are not checked (`RingBufferAdversaryDamageNoHeaderCheck.cfg`) | `InOrderAndWhole` |
| The content is not checked (`RingBufferAdversaryDamageContentNotChecked.cfg`) | `InOrderAndWhole` |
| The reader does not look whether the position it published is still its own (`RingBufferAdversaryDamageOwnPositionNotChecked.cfg`) | `EveryMessageTaken` |
| A reserved message is waited for without limit (`RingBufferAdversaryDamageNoTimeLimit.cfg`) | `EveryMessageTaken` |
| A sleeping thread never wakes by itself (`RingBufferAdversaryDamageNeverWakesByItself.cfg`) | `EveryMessageTaken` |
| A writer that finds the ring buffer full does not publish what is reserved (`RingBufferAdversaryWriterStopsNotPublished.cfg`) | `EveryMessageTaken`: another writer reserved the slots and stopped before publishing them, so the reader's time limit never starts, and this writer waits for ever |

Without the look at the reserved position after a copy, every property still holds here, because a message takes one step to copy. In section 10, where a copy takes two, the check value finds what it would.

---

## 9. Losing a connection and making another: RingBufferReconnect.tla {#ring_buffer_reconnect}

**The code.** None yet. A sender sends the records of its WAL, and a receiver applies them. On each new connection the receiver asks for those after the last it applied. A connection may close at any
step, and the next may be made, and closed, before either program's thread has been told of the first. The sender may be held up in the middle of copying a record while all of that happens.

**The properties.**

| Property | Meaning |
|---|---|
| `EachRecordOnceInOrder` | The receiver applies record 1, then 2, and so on: none twice, none missed |
| `NeverUsedAfterRelease` | No thread reads or writes memory that has been released |
| `AllAppliedInTheEnd` | Once connections stop being lost, every record is applied |
| `OldMemoryGoes` | The memory of every closed connection is released in the end |

**As designed** (`RingBufferReconnect.cfg`, four records and four connections): every property holds, over 46,083 distinct states.

**With damage** (`RingBufferReconnectDamage.cfg`): any two records that have been written and not yet taken may be damaged, before the connection closes or after it, while the receiver reads what is left. The receiver closes the connection at the damaged record and takes nothing after it. Every property holds, over
590,932 distinct states. No record is damaged on the last connection, because there would be no other on which to ask for it again.

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| A program holds the memory only once its thread is told of the connection (`RingBufferReconnectShareWhenTold.cfg`) | `NeverUsedAfterRelease` |
| The memory is released as soon as the connection closes (`RingBufferReconnectReleaseAtClose.cfg`) | `NeverUsedAfterRelease` |
| A new connection uses the memory of the old one again (`RingBufferReconnectSameMemory.cfg`) | `EachRecordOnceInOrder` |
| A receiver told of a new connection goes on reading the old one (`RingBufferReconnectReadsBoth.cfg`) | `EachRecordOnceInOrder` |
| A receiver steps over a damaged record and goes on (`RingBufferReconnectDamageSteppedOver.cfg`) | `EachRecordOnceInOrder` |

---

## 10. Damage to the memory: RingBufferDamage.tla {#ring_buffer_damage}

**The code.** `SharedRingBufferWriter.hpp`, `SharedRingBufferReader.hpp`, `SharedRingBufferSenderPart.hpp` and `SharedRingBufferReaderPart.hpp`. One writer sends messages of one or two slots, and at any step one value in the memory may be overwritten with any other: a mark, a length, a check value, the content of a slot, the published reserved position,
or the reader's position.

**The properties.**

| Property | Meaning |
|---|---|
| `NothingImpossibleUsed` | No impossible length is used |
| `EveryMessageNextAndWhole` | Every message handed on is the next one, and all of it is from that one message |
| `NeverStopsUnnoticed` | In the end every message has been received, or the connection has been closed |

**As designed** (`RingBufferDamage.cfg`, four slots and four messages): every property holds, over 134,189 distinct states. The writer waits when the ring buffer is full. With a writer that closes the connection instead, every property holds over 138,226. With five slots, five messages and up to three slots for each, every property holds over 3,075,370.

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| The check value does not depend on the position and the length (`RingBufferDamageNoHeaderCheck.cfg`) | `EveryMessageNextAndWhole` |
| The check value does not depend on the content (`RingBufferDamageContentNotChecked.cfg`) | `EveryMessageNextAndWhole` |
| The sender reserves from the position in the shared memory (`RingBufferDamagePositionShared.cfg`) | `EveryMessageNextAndWhole` |
| The reader waits for ever for a reserved message (`RingBufferDamageNoTimeLimit.cfg`) | `NeverStopsUnnoticed` |
| The reader does not look whether the position it published is still its own (`RingBufferDamageOwnPositionNotChecked.cfg`) | `NeverStopsUnnoticed`: the position goes back a little, a waiting writer finds the ring buffer full, and the reader finds it empty |

**The limit of the design.** With two values overwritten, each at any step (`RingBufferDamageTwice.cfg`, three slots and three messages), every message handed on is still the next one, whole, over all 674,411 distinct states. TLC does find a connection that stops without
anyone noticing: a mark is damaged, and then the published reserved position, which would have shown that a message was missing.

**Checks that are not needed.** With any one of `CheckAfterCopy`, `CheckLaterMark` and `CheckPosition` turned off, every property still holds, because the others catch the same damage. For `CheckAfterCopy` that is `RingBufferDamageNoCheckAfterCopy.cfg`, over
73,338 distinct states. They find it sooner and say what is wrong, and `CheckAfterCopy` does not depend on a checksum. `CheckLength` is needed: the length is used for the copy before the check value can be worked out.

---

## 11. Commands one way and reports the other: RingBufferBothWays.tla {#ring_buffer_both_ways}

**The code.** None yet. The sequencer's own thread takes reports and sends new commands, and closes the connection if it has no room. Another of its threads sends the commands of a catch-up first, and waits for room. The engine
sends every report of one command before it takes the next, and takes none while too many reports have not been taken. Messages are only counted, because sections 6 and 7 check how they are passed.

**The properties.**

| Property | Meaning |
|---|---|
| `NeverStopsForEver` | In the end every command has been applied and every report taken, or the connection has been closed |
| `ReportsAlwaysHaveRoom` | The engine never finds the ring buffer for reports full |
| `CatchUpNeverCloses` | The connection is not closed while a catch-up is going on |

**As designed:** every property holds.

| Room for commands | Room for reports | Commands | Most reports for one | The engine pauses at | Distinct states | Result |
|---|---|---|---|---|---|---|
| 3 | 5 | 12 | 3 | 3 | 836 | holds (the configuration as committed) |
| 8 | 13 | 80 | 6 | 8 | 55,253 | holds |

`ReportsAlwaysHaveRoom` depends on the size: there must be room for one report fewer than the number the engine pauses at, and for all the reports of one more command.

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| The thread that takes reports waits for room to send a command (`RingBufferBothWaysSequencerWaits.cfg`) | `NeverStopsForEver` |
| There is room for one report fewer (`RingBufferBothWaysTooSmall.cfg`) | `ReportsAlwaysHaveRoom` |

An engine that waits for room, where the design has it close the connection, does not stop for ever, even with room for a single report. What matters is that the thread taking the reports never waits.

---

## 12. Agreeing to use shared memory: RingBufferSetUp.tla {#ring_buffer_set_up}

**The code.** None yet. Two programs joined by a socket each say which run of the program they are. Each waits to read that from the other before it makes its offer, because three failures counted between two runs make a program offer no memory, and they no longer count once
either has been started again. Each then sends an offer, which carries the memory they have made or says that they could make none, and then an answer, which says whether they can use what the other
offered. If both answers are yes, messages go through the memory, and otherwise through the socket. Either program may be unable to make the memory, may refuse what it is offered, and may die, or stop for ever with its socket open, at any step.

**The properties.**

| Property | Meaning |
|---|---|
| `BothSettleOnTheSame` | One program never uses the memory while the other uses the socket |
| `NoRefusalAfterARestart` | A program never refuses memory to one that has been started again, because of failures before it was |
| `NothingSentIsLeftBehind` | A program that finds the connection over has taken everything that the other sent on it |
| `NoMemoryLeftOver` | A program that uses the socket after all, or whose connection is over, holds no memory |
| `NeverLeftWaiting` | In the end a program has settled and taken every message, or its connection is over. A program that has settled may wait for one that has stopped, which is a matter for the leases |

**As designed** (`RingBufferSetUp.cfg`, three messages each way): every property holds, over 57,317 distinct states. With twelve messages each way, every property holds over 3,633,782.

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| A program makes its offer without waiting to hear which run the other is (`RingBufferSetUpOffersTooSoon.cfg`) | `NoRefusalAfterARestart` |
| A program goes by its own answer alone (`RingBufferSetUpOwnAnswerOnly.cfg`) | `BothSettleOnTheSame` |
| A program stops as soon as it finds the socket closed (`RingBufferSetUpStopsAtClose.cfg`) | `NothingSentIsLeftBehind` |
| A program that uses the socket after all keeps the memory it was offered (`RingBufferSetUpKeepsMemory.cfg`) | `NoMemoryLeftOver` |
| A program waits for an offer or an answer without limit (`RingBufferSetUpNoTimeLimit.cfg`) | `NeverLeftWaiting` |

---

## 13. Giving up shared memory that keeps failing: RingBufferGiveUp.tla {#ring_buffer_give_up}

**The code.** None yet. Two programs count the connections through shared memory that failed between them. When either has counted three it offers no memory, and the next connection uses the socket. Either program may find a failure, or both on one connection. A connection may also close for a reason that is not
counted, and either program may be started again at any step. The ten minutes within which the failures must come are left out: the model has them all come within it.

**The properties.**

| Property | Meaning |
|---|---|
| `NeverFailsMoreThanTheLimit` | Shared memory never fails more than three times between the same two runs of the programs |
| `OnlyGivesUpAtTheLimit` | The socket is used only after three failures between those two runs |

**As designed** (`RingBufferGiveUp.cfg`, three failures, each program run three times): every property holds, over 1,001 distinct states.

**Made to fail.**

| Change | Property TLC found violated |
|---|---|
| Only the program that finds a failure counts it (`RingBufferGiveUpOnlyFinderCounts.cfg`) | `NeverFailsMoreThanTheLimit` |
| A failure that both programs find is counted twice (`RingBufferGiveUpCountsTwice.cfg`) | `OnlyGivesUpAtTheLimit` |
| A program connects again before it has read the old socket to its end (`RingBufferGiveUpConnectsTooSoon.cfg`) | `NeverFailsMoreThanTheLimit` |
| A program keeps its count when the other has been started again (`RingBufferGiveUpRemembersAfterRestart.cfg`) | `OnlyGivesUpAtTheLimit` |
