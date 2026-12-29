// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/ExpandableSlabAllocator.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

#include <fmt/format.h>

#include <pubsub_itc_fw/EmptySlabQueue.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/SlabAllocator.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>

namespace pubsub_itc_fw {

#ifdef PUBSUB_ITC_FW_PAUSE_BEFORE_SLAB_SWITCH
// Defined by tests/SlabSwitchRaceTest.cpp, the only program that compiles this file with the macro defined.
void pause_before_slab_switch(const SlabAllocator& full_slab);
#endif

namespace {
// Far above any honest drain -- that is bounded by the live slab count, single digits in
// practice -- and far below a real spin, which reaches millions within the budget.
constexpr int64_t minimum_spin_iterations_before_tripwire = 1000;
} // namespaces

bool drain_loop_has_stalled(int64_t loop_iterations, bool deadline_exceeded) {
    return deadline_exceeded && loop_iterations > minimum_spin_iterations_before_tripwire;
}

ExpandableSlabAllocator::ExpandableSlabAllocator(size_t slab_size) : slab_size_{slab_size} {
    if (slab_size_ == 0) {
        throw PreconditionAssertion("ExpandableSlabAllocator: slab_size must be greater than zero", __FILE__, __LINE__);
    }

    for (auto& p : pages_) {
        p.store(nullptr, std::memory_order_relaxed);
    }

    append_new_slab();
}

ExpandableSlabAllocator::~ExpandableSlabAllocator() {
    for (const std::atomic<Page*>& page_entry : pages_) {
        Page* page = page_entry.load(std::memory_order_relaxed);
        if (page == nullptr) {
            break; // pages are allocated sequentially; first null means no more pages
        }
        for (auto& slot : page->slots) {
            delete slot.load(std::memory_order_relaxed);
        }
        delete page;
    }
}

SlabAllocator* ExpandableSlabAllocator::load_slab_reactor(int slot) const {
    const int page_index = slot >> page_bits;
    const int slot_index = slot & (page_size - 1);
    Page* page = pages_[page_index].load(std::memory_order_relaxed);
    return page->slots[slot_index].load(std::memory_order_relaxed);
}

ExpandableSlabAllocator::Page* ExpandableSlabAllocator::page_for_slot(int slot) const {
    return pages_[slot >> page_bits].load(std::memory_order_relaxed);
}

void ExpandableSlabAllocator::release_slot(int slot) {
    // Pushes the slot onto the intrusive free list for reuse. Called only after the slab
    // occupying it has been destroyed, so nothing can still reach it through the registry.
    //
    // The generation is bumped here rather than on reuse so that the window in which a slot
    // is free is already a different generation from the one handles were issued against.
    // A handle outliving its slab is a caller bug either way; this makes deallocate() reject
    // it from the moment the slab dies, instead of only once the slot is handed out again.
    Page* page = page_for_slot(slot);
    const int slot_index = slot & (page_size - 1);
    page->generations[slot_index].fetch_add(1, std::memory_order_release);
    page->next_free[slot_index] = free_slot_head_;
    free_slot_head_ = slot;
    ++free_slot_count_;
}

std::tuple<SlabHandle, void*> ExpandableSlabAllocator::allocate(size_t size) {
#ifdef PUBSUB_ITC_FW_THREAD_CHECKS
    allocating_thread_.check();
#endif
    if (size == 0) {
        throw PreconditionAssertion("ExpandableSlabAllocator::allocate: size must be greater than zero", __FILE__, __LINE__);
    }

    if (size > slab_size_) {
        throw PreconditionAssertion("ExpandableSlabAllocator::allocate: size exceeds slab_size", __FILE__, __LINE__);
    }

    drain_empty_slab_queue();

    SlabAllocator* current = load_slab_reactor(current_slab_slot_);

    // Opportunistic self-reclaim of the current slab. The current slab is
    // never reclaimed via the empty-slab queue (only non-current slabs are),
    // so the bump pointer would otherwise grow until the slab fills up. If
    // the application thread has drained all outstanding allocations on the
    // current slab, we can safely reset the bump pointer here and reuse the
    // existing slab memory.
    //
    // Safety: this is the only allocator thread; outstanding_count() == 0
    // implies no deallocator can be active for this slab, so its state is
    // stable.
    if (current->outstanding_count() == 0) {
        current->reset();
    }

    void* ptr = current->allocate(size);

    if (ptr == nullptr) {
        current = append_new_slab();
        ptr = current->allocate(size);
    }

    if (ptr == nullptr) {
        throw PubSubItcException("ExpandableSlabAllocator::allocate: allocation failed after chaining a new slab -- "
                                 "this should not happen; mmap may have failed during slab construction");
    }

    return {make_slab_handle(current_slab_slot_, current_slab_generation_), ptr};
}

void ExpandableSlabAllocator::deallocate(SlabHandle handle, void* ptr) {
    if (ptr == nullptr) {
        throw PreconditionAssertion("ExpandableSlabAllocator::deallocate: ptr must not be nullptr", __FILE__, __LINE__);
    }

    const int slot = slab_handle_slot(handle);

    if (slot < 0 || slot >= max_pages * page_size) {
        throw PreconditionAssertion("ExpandableSlabAllocator::deallocate: handle slot out of range", __FILE__, __LINE__);
    }

    const int page_index = slot >> page_bits;
    const int slot_index = slot & (page_size - 1);

    // Acquire page pointer published by the reactor with release.
    Page* page = pages_[page_index].load(std::memory_order_acquire);
    if (page == nullptr) {
        throw PreconditionAssertion("ExpandableSlabAllocator::deallocate: handle refers to an unallocated page", __FILE__, __LINE__);
    }

    // Acquire slab pointer. The reactor stores with release on slab creation and
    // stores nullptr with release on slab destruction.
    SlabAllocator* slab = page->slots[slot_index].load(std::memory_order_acquire);
    if (slab == nullptr) {
        throw PreconditionAssertion("ExpandableSlabAllocator::deallocate: slab has already been destroyed", __FILE__, __LINE__);
    }

    // Read after the slab pointer, and compared last. The reactor bumps the generation
    // before publishing a new slab into the slot, both with release, so a thread that has
    // seen the new slab pointer must also see the new generation -- and a handle from the
    // slot's previous occupant is rejected here rather than freeing into the new slab.
    const uint32_t current_generation = page->generations[slot_index].load(std::memory_order_acquire);
    if (current_generation != slab_handle_generation(handle)) {
        throw PreconditionAssertion("ExpandableSlabAllocator::deallocate: handle is stale -- its slab has been destroyed "
                                    "and the registry slot reused",
                                    __FILE__, __LINE__);
    }

    slab->deallocate(ptr);
}

int ExpandableSlabAllocator::slab_count() const {
    return slab_slot_count_;
}

int ExpandableSlabAllocator::free_slot_count() const {
    return free_slot_count_;
}

size_t ExpandableSlabAllocator::slab_size() const {
    return slab_size_;
}

void ExpandableSlabAllocator::drain_empty_slab_queue() {
    // Collect all slab IDs from the queue before processing any of them.
    // The Vyukov MPSC queue threads pointers through the embedded node inside
    // each SlabAllocator. Destroying a slab while still traversing the queue
    // frees the node that the queue's internal head pointer may still reference,
    // causing a use-after-free. Separating collection from processing ensures
    // the queue traversal completes before any slab is reset or destroyed.
    //
    // The vector allocation here is not a hot-path concern. This function only
    // does real work when one or more slabs have become fully empty, which is an
    // infrequent event relative to the steady-state allocation rate. On the
    // common path the queue is empty and the vector is never allocated at all.
    std::vector<int> ids_to_reclaim;

    // Safety tripwire. The drain loop is bounded by the number of live slabs;
    // exceeding any sane multiple of that is a strong signal of a queue-state
    // corruption. Rather than spin until OOM, fail fast with a descriptive
    // exception so the reactor terminates cleanly and the operator can see
    // what went wrong.
    //
    // Note on the threshold: it is in wall-clock time, not iteration count. A
    // tight retry loop on a modern CPU runs in tens of nanoseconds per
    // iteration, so a sub-millisecond preemption window can easily cover
    // hundreds of thousands of iterations. One second is a generous budget
    // that allows any legitimate preemption to be resolved by the kernel
    // scheduler.
    //
    // Wall-clock time alone does not describe progress, so the tripwire requires both a
    // spent budget and a loop that has actually spun. The two states are separable by
    // iteration count: a self-loop or stuck producer runs millions of iterations inside
    // the budget, while a thread the scheduler has not run manages one. See
    // drain_loop_has_stalled.
    //
    int64_t loop_iterations = 0;
    int64_t retry_count = 0;
    int64_t got_item_count = 0;
    int last_got_slab_id = -1;
    int64_t same_id_repeats = 0;
    const auto tripwire_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);

    for (;;) {
        ++loop_iterations;
        // The clock is read every iteration and the result passed in, rather than being
        // short-circuited away by the cheaper test. That read yields the few tens of
        // nanoseconds a mid-enqueue producer needs to finish, which keeps a Retry spin from
        // starving the producer it is waiting on and slowing slab reclamation.
        const bool deadline_exceeded = std::chrono::steady_clock::now() > tripwire_deadline;
        if (drain_loop_has_stalled(loop_iterations, deadline_exceeded)) {
            // Facts first, conclusion last. The previous wording opened with
            // "likely a corrupted lock-free queue state" while its own diagnostics
            // said the queue was empty and no id had repeated, and it sent a reader
            // hunting a lock-free bug that did not exist.
            throw PubSubItcException(fmt::format("ExpandableSlabAllocator::drain_empty_slab_queue: spun {} iterations in over one second without "
                                                 "draining the queue. got_item={} retry={} last_slab_id={} same_id_repeats={} live_slabs={} "
                                                 "ids_to_reclaim.size={}. A self-loop or a stuck producer would give a high retry or "
                                                 "same_id_repeats count against few or no items taken.",
                                                 loop_iterations, got_item_count, retry_count, last_got_slab_id, same_id_repeats, slab_slot_count_,
                                                 ids_to_reclaim.size()));
        }

        int slab_id = -1;
        const DequeueResult result = empty_slab_queue_.try_dequeue(slab_id);

        if (result == DequeueResult::GotItem) {
            ++got_item_count;
            if (slab_id == last_got_slab_id) {
                ++same_id_repeats;
            } else {
                last_got_slab_id = slab_id;
                same_id_repeats = 0;
            }
            if (slab_id >= 0 && slab_id < slab_slot_count_) {
                ids_to_reclaim.push_back(slab_id);
            }
        } else if (result == DequeueResult::Retry) {
            ++retry_count;
            continue;
        } else {
            // Empty. Exit the loop. We deliberately do NOT call
            // EmptySlabQueue::reset_to_empty(): doing so would race with any
            // producer that did tail_.exchange(node) since our last drain.
            // Such a producer holds prev = (what tail_ was before its
            // exchange) and is about to do prev->next.store(node). If we
            // overwrite tail_ to point at the queue's dummy_ in between, we
            // both (a) lose the producer's exchange (their node is now
            // unreachable from tail_) and (b) silently allow the producer's
            // later store to land on a node that we may be about to destroy
            // in the reclamation phase below. The Vyukov pattern handles
            // this correctly without any reset: the popped node naturally
            // becomes the new sentinel (head_/tail_ point at it) and stays
            // alive until the NEXT drain confirms head_ has moved past it.
            break;
        }
    }

    // Vyukov sentinel reclamation. The most-recently-popped slab in this
    // drain becomes the queue's new sentinel: head_ ends pointing at its
    // node, and any producer in mid-enqueue may hold its node as `prev`. We
    // hold that slab over to the NEXT drain. The slab that was deferred from
    // the PREVIOUS drain is now safe to destroy: a successful GotItem in
    // this drain means head_ has advanced past it, which in turn means the
    // producer that put a successor in front of it has completed its store
    // (and therefore no producer holds the previously-deferred slab's node
    // as `prev` any longer).
    //
    // If this drain popped nothing (got_item_count == 0), head_ has not
    // moved; the previously-deferred slab remains deferred.
    if (!ids_to_reclaim.empty()) {
        const int new_deferred = ids_to_reclaim.back();
        ids_to_reclaim.pop_back();
        if (deferred_reclaim_slot_ >= 0) {
            ids_to_reclaim.push_back(deferred_reclaim_slot_);
        }
        deferred_reclaim_slot_ = new_deferred;
    }

    // Under the current design no slab on the queue is the current slab
    // (only non-current slabs are enqueued; see SlabAllocator::deallocate
    // and ExpandableSlabAllocator::append_new_slab). All reclaimed slabs are
    // therefore destroyed, not reset.
    for (const int id : ids_to_reclaim) {
        if (id == current_slab_slot_) {
            throw PubSubItcException("ExpandableSlabAllocator::drain_empty_slab_queue: "
                                     "current slab appeared in the empty-slab queue. "
                                     "This is a design invariant violation: the current slab must "
                                     "never be enqueued because it is self-reclaimed inline.");
        }
        const int page_index = id >> page_bits;
        const int slot_index = id & (page_size - 1);
        Page* page = pages_[page_index].load(std::memory_order_relaxed);
        SlabAllocator* slab = page->slots[slot_index].load(std::memory_order_relaxed);
        // Release-store so workers that load with acquire see nullptr for this slot.
        page->slots[slot_index].store(nullptr, std::memory_order_release);
        delete slab;

        // Returned only now, at the point of destruction, rather than when the slab was
        // dequeued. The Vyukov deferral holds the most recently popped slab over to the next
        // drain precisely because a producer may still hold its node, and recycling the slot
        // any earlier would hand it to a new slab while that is still true.
        release_slot(id);
    }
}

SlabAllocator* ExpandableSlabAllocator::append_new_slab() {
    // Switch the previously-current slab (if any) to non-current, giving up this
    // thread's hold on it. From this point on, the deallocator that frees its last
    // outstanding chunk puts it on the empty-slab queue. If no chunk is
    // outstanding, giving up the hold takes its count to zero, no deallocator will
    // ever run on it, and this thread puts it on the queue itself. Exactly one
    // party does, and that party is the last to touch the slab, so no deallocator
    // can still be reading it when it is destroyed (see SlabAllocator).
    if (current_slab_slot_ >= 0) {
        SlabAllocator* old_current = load_slab_reactor(current_slab_slot_);
        if (old_current != nullptr) {
#ifdef PUBSUB_ITC_FW_PAUSE_BEFORE_SLAB_SWITCH
            pause_before_slab_switch(*old_current);
#endif
            if (old_current->stop_being_current()) {
                old_current->queue_node().next.store(nullptr, std::memory_order_relaxed);
                empty_slab_queue_.enqueue(&old_current->queue_node());
            }
        }
    }

    // A released slot is preferred over a fresh one, which is what keeps the registry a bound
    // on concurrently live slabs rather than on the number a process may ever rotate through.
    int new_id = -1;
    if (free_slot_head_ >= 0) {
        new_id = free_slot_head_;
        free_slot_head_ = page_for_slot(new_id)->next_free[new_id & (page_size - 1)];
        --free_slot_count_;
    } else {
        if (slab_slot_count_ >= max_pages * page_size) {
            throw PubSubItcException("ExpandableSlabAllocator::append_new_slab: registry capacity exhausted (max " + std::to_string(max_pages * page_size) +
                                     " concurrently live slabs). Released slots are reused, so reaching this means that many slabs "
                                     "are live at once: chunks are being held rather than leaked slot ids. Look for allocations that "
                                     "are never freed, or an application thread that has stopped consuming.");
        }
        new_id = slab_slot_count_++;
    }

    const int page_index = new_id >> page_bits;
    const int slot_index = new_id & (page_size - 1);

    // Allocate the page if this is the first slot in it.
    if (pages_[page_index].load(std::memory_order_relaxed) == nullptr) {
        Page* new_page = new Page();
        // Release-store so workers can acquire the page pointer before accessing slots.
        pages_[page_index].store(new_page, std::memory_order_release);
    }

    auto* new_slab = new SlabAllocator(slab_size_, new_id, empty_slab_queue_);
    // Release-store so workers that load with acquire see the fully constructed slab.
    Page* page = pages_[page_index].load(std::memory_order_relaxed);
    page->slots[slot_index].store(new_slab, std::memory_order_release);

    current_slab_slot_ = new_id;
    // The generation every handle issued against this slab will carry. Read after the slab is
    // published, which is safe because only this thread writes it: release_slot() bumped it
    // when the slot was freed, so a reused slot is already on a value no live handle holds.
    current_slab_generation_ = page->generations[slot_index].load(std::memory_order_relaxed);
    return new_slab;
}

} // namespaces
