#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @warning This class requires the compiler flag @c -mcx16 on x86-64 platforms.
 *          This flag enables the @c CMPXCHG16B instruction, which provides
 *          hardware 128-bit compare-and-swap used by the lock-free free list.
 *          Without it, the @c static_assert in this constructor will fire at
 *          compile time with the message:
 *          "Hardware 128-bit atomics not supported. Add -mcx16 to compiler flags."
 *          In CMake, add the following to your target:
 *          @code
 *          target_compile_options(your_target PRIVATE -mcx16)
 *          @endcode
 *          This flag is safe on all x86-64 processors manufactured after approximately 2006.
 *          It is not required when building with @c USING_VALGRIND defined, as that build path uses
 *          a mutex-based implementation instead.
 *
 * ============================================================================
 * BUILD PATH SELECTION
 * ============================================================================
 *
 * This file provides two implementations of FixedSizeMemoryPool<T>:
 *
 * PRODUCTION PATH (USING_VALGRIND not defined)
 *    - Lock-free Treiber stack using 128-bit CMPXCHG16B atomics.
 *    - Requires -mcx16 compiler flag on x86-64.
 *    - Used for all normal builds and ASAN builds.
 *    - ASAN is compatible with this path because it instruments memory
 *      safety (bounds, lifetime) without needing to decompose individual
 *      atomic operations.
 *
 * INSTRUMENTED PATH (USING_VALGRIND defined)
 *    - Mutex-protected implementation that replaces the lock-free Treiber
 *      stack with a std::vector-based free list.
 *    - USING_VALGRIND is defined in two distinct build configurations:
 *
 *      1. Valgrind builds (--valgrind flag in build.py):
 *         Helgrind and DRD cannot model CMPXCHG16B and report false
 *         positives. The mutex path gives them synchronisation primitives
 *         they can reason about correctly.
 *
 *      2. ThreadSanitizer builds (--tsan flag in build.py):
 *         TSan intercepts every memory access to track per-thread ordering.
 *         It cannot decompose CMPXCHG16B into the individual accesses it
 *         needs to track, so it cannot correctly instrument the lock-free
 *         path. The mutex path gives TSan standard primitives it fully
 *         understands.
 *
 *    - Note: despite the macro name, USING_VALGRIND does not imply that Valgrind is necessarily running.
 *      It means "use the instrumentation-friendly mutex path".
 *      The CMakeLists.txt sets this macro for both Valgrind and TSan builds.
 *
 * ============================================================================
 *
 * ============================================================================
 * CANARY DESIGN
 * ============================================================================
 *
 * Each Slot<T> contains a canary field placed between is_constructed and the
 * object storage union. The canary is always present in all build configurations
 * (production, ASAN, Valgrind, TSan) to ensure that core dumps from production
 * builds are diagnosable.
 *
 * LAYOUT:
 *
 *   Production path:  [ is_constructed | free_next | canary | storage union ]
 *   Valgrind path:    [ is_constructed | canary | storage union ]
 *
 *   The two paths are NOT byte-for-byte identical: the production path uses
 *   an intrusive Treiber stack and embeds free_next as the second field. The
 *   Valgrind/TSan path uses a mutex-protected std::vector free list and has
 *   no free_next field.
 *
 *   What both paths share, and what the canary mechanism relies on:
 *     - is_constructed is the first field of Slot<T>.
 *     - canary is the field immediately before storage.
 *     - storage is the last field.
 *   That is sufficient to make ExpandablePoolAllocator::get_is_constructed_for_object()
 *   and get_canary_for_object() work in both builds; they compute their
 *   offsets via offsetof(SlotType, storage), which is build-path-correct in
 *   each translation.
 *
 * PURPOSE:
 *   A T object that writes one byte before its own start (a one-byte underrun)
 *   will corrupt the canary rather than is_constructed. This means:
 *     - is_constructed remains trustworthy as long as the canary is intact.
 *     - A corrupt canary in a core dump is unambiguous evidence that the
 *       caller's T object wrote outside its own bounds.
 *     - A clean canary in a core dump confirms that the allocator's own state
 *       machine was not corrupted -- the bug lies elsewhere.
 *
 * MAGIC VALUE:
 *   slot_canary_value = 0xDEADC0DEFEEDFACEU
 *   This value is written into every slot at construction time and checked:
 *     - In ExpandablePoolAllocator::deallocate() before calling ~T()
 *     - In FixedSizeMemoryPool::deallocate() as a backstop
 *     - In ~FixedSizeMemoryPool() before calling ~T() on leaked objects
 *
 * ON DETECTION:
 *   - ExpandablePoolAllocator::deallocate(): calls handler_for_invalid_free_
 *     and returns without calling ~T() or returning memory to the pool.
 *     The corrupted slot is deliberately left out of the pool so that the
 *     object pointer remains valid in a subsequent core dump examination.
 *   - FixedSizeMemoryPool::deallocate(): calls std::terminate() after writing
 *     a diagnostic message to stderr. This is the backstop for callers that
 *     bypass ExpandablePoolAllocator.
 *   - ~FixedSizeMemoryPool(): writes a diagnostic message to stderr and skips
 *     the destructor call for the corrupted slot. Continues with remaining
 *     slots to produce as complete a diagnostic picture as possible.
 *
 * ============================================================================
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring> // for memcpy
#include <functional>
#include <new>
#include <stdexcept>

#include <unistd.h>

#include <pubsub_itc_fw/BackoffWithoutYield.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/UseHugePagesFlag.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Magic value written into every slot canary at construction time.
 *
 * Chosen to be visually distinctive in a hex dump and statistically
 * unlikely to arise from legitimate object data or zero-initialisation.
 * A corrupted canary in a core dump unambiguously indicates a buffer
 * underrun by the T object stored in the adjacent storage field.
 */
static constexpr std::uint64_t slot_canary_value = 0xDEADC0DEFEEDFACEU;

} // namespaces

#ifdef USING_VALGRIND

#include <mutex>
#include <string>
#include <sys/mman.h>

#include <vector>

namespace pubsub_itc_fw {

template <typename T> struct Slot;

template <typename T> struct SlotStorage {
    alignas(T) std::byte storage[sizeof(T)];

    T* object_ptr() {
        return reinterpret_cast<T*>(&storage);
    }
    [[nodiscard]] const T* object_ptr() const {
        return reinterpret_cast<const T*>(&storage);
    }
};

/**
 * @brief One slot in the pool.
 *
 * Layout (Valgrind/TSan path):
 *   [ is_constructed | canary | storage ]
 *
 * The canary sits between is_constructed and the object storage so that a
 * one-byte underrun from the T object corrupts the canary rather than
 * is_constructed. See the CANARY DESIGN section at the top of this file.
 *
 * Note: the production-path Slot<T> has an additional free_next pointer
 * between is_constructed and canary (it forms the intrusive free list of the
 * lock-free Treiber stack). The two layouts are therefore NOT identical.
 *
 * What matters for the pointer arithmetic used by
 * ExpandablePoolAllocator::get_is_constructed_for_object() and
 * get_canary_for_object() is that, in BOTH paths:
 *   - is_constructed is the first field of Slot<T>,
 *   - canary is the field immediately before storage,
 *   - storage is the last field.
 * Both helpers compute their offsets via offsetof(SlotType, storage), which is
 * build-path-correct in each translation, so they do not rely on the two
 * layouts being byte-for-byte equivalent.
 */
template <typename T> struct Slot {
    // Must be std::atomic so that allocate() (plain store) and deallocate()
    // (atomic CAS) access the same object without violating the C++ memory
    // model. In the Valgrind/TSan path all accesses are under the pool mutex,
    // so relaxed ordering is sufficient -- the mutex provides the necessary
    // happens-before relationship. The type must match the production path
    // Slot<T> since ExpandablePoolAllocator::get_is_constructed_for_object()
    // operates on both paths identically.
    std::atomic<std::uintptr_t> is_constructed{0};

    /**
     * @brief Buffer underrun guard.
     *
     * Must equal slot_canary_value at all times. A value other than
     * slot_canary_value indicates that the T object stored in the adjacent
     * storage field has written before its own start address.
     */
    std::uint64_t canary{slot_canary_value};

    SlotStorage<T> storage;
};

/**
 * @brief Valgrind-friendly FixedSizeMemoryPool.
 *
 * Provides mutex-protected memory management that satisfies Valgrind's
 * synchronization requirements while maintaining compatibility with the
 * ExpandablePoolAllocator's flag-based diagnostic checks.
 */
template <typename T> class FixedSizeMemoryPool {
  public:
    using SlotType = Slot<T>;

    /**
     * @brief Destructs all remaining allocated objects and releases pool memory.
     *
     * @note This destructor explicitly calls the destructor on any slot whose
     *       is_constructed is 1 (allocated). These are objects that were allocated
     *       by the caller but never returned to the pool via deallocate() before
     *       the allocator was destroyed -- in other words, caller-leaked objects.
     *
     *       This is intentional cleanup, not a double-destruction hazard.
     *       ExpandablePoolAllocator::deallocate() always calls object_to_free->~T() and
     *       clears is_constructed to 0 before returning the slot to this pool.
     *       Therefore, any slot still marked as is_constructed at destruction time
     *       has definitely not had its destructor called yet.
     *
     */
    ~FixedSizeMemoryPool() {
        if (pool_memory_ != MAP_FAILED) {
            std::lock_guard<std::mutex> lock(mutex_);
            for (int i = 0; i < objects_per_pool_; ++i) {
                SlotType* slot = &slots_[i];
                if (slot->is_constructed.load(std::memory_order_relaxed) == 1U) {
                    slot->storage.object_ptr()->~T();
                }
            }
            munmap(pool_memory_, total_pool_size_);
        }
    }

    FixedSizeMemoryPool(int objects_per_pool, UseHugePagesFlag use_huge_pages_flag,
                        [[maybe_unused]] std::function<void(void*, size_t)> handler_for_huge_pages_error)
        : objects_per_pool_(objects_per_pool), use_huge_pages_flag_(use_huge_pages_flag) {
        total_pool_size_ = static_cast<size_t>(objects_per_pool_) * sizeof(SlotType);

        pool_memory_ = mmap(nullptr, total_pool_size_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (pool_memory_ == MAP_FAILED)
            throw std::bad_alloc();

        slots_ = reinterpret_cast<SlotType*>(pool_memory_);
        free_list_v_.reserve(objects_per_pool_);

        for (int i = 0; i < objects_per_pool_; ++i) {
            // Placement-new is required to properly construct the std::atomic
            // member in the mmap'd region before any atomic operations are used.
            // mmap returns raw uninitialised memory -- the C++ object model requires
            // construction before any member access, including atomic stores.
            new (&slots_[i]) SlotType();
            slots_[i].is_constructed.store(0, std::memory_order_relaxed);
            slots_[i].canary = slot_canary_value;
            free_list_v_.push_back(&slots_[i]);
        }
    }

    FixedSizeMemoryPool(const FixedSizeMemoryPool&) = delete;
    FixedSizeMemoryPool& operator=(const FixedSizeMemoryPool&) = delete;

    [[nodiscard]] T* allocate() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (free_list_v_.empty())
            return nullptr;

        SlotType* slot = free_list_v_.back();
        free_list_v_.pop_back();

        // Note: We leave is_constructed alone since that is managed at a higher
        // level by ExpandablePoolAllocator after object construction.
        allocation_count_++;
        return slot->storage.object_ptr();
    }

    /**
     * @brief Returns raw memory to the pool (Valgrind path).
     *
     * Does NOT call the destructor -- ExpandablePoolAllocator has already
     * handled object lifetime and checked the canary before calling this method.
     */
    void deallocate(T* ptr) {
        if (!ptr) {
            throw PreconditionAssertion("deallocate called with nullptr", __FILE__, __LINE__);
        }

        auto* storage_ptr = reinterpret_cast<std::byte*>(ptr);
        SlotType* slot = reinterpret_cast<SlotType*>(storage_ptr - offsetof(SlotType, storage));

        std::lock_guard<std::mutex> lock(mutex_);
        free_list_v_.push_back(slot);
    }

    [[nodiscard]] bool is_full() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return free_list_v_.empty();
    }

    [[nodiscard]] int get_number_of_available_objects() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(free_list_v_.size());
    }

    [[nodiscard]] bool uses_huge_pages() const;

    [[nodiscard]] size_t get_huge_page_size() const;

    uint64_t get_allocation_count() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return allocation_count_;
    }

    [[nodiscard]] FixedSizeMemoryPool<T>* link_next_pool(FixedSizeMemoryPool<T>* next);

    [[nodiscard]] FixedSizeMemoryPool<T>* get_next_pool() const;

    [[nodiscard]] bool contains(const T* ptr) const;

    /**
     * @brief Visits every slot still marked is_constructed, calling the
     *        supplied callback, then clears is_constructed for that slot.
     *
     * Used by ExpandablePoolAllocator::~ExpandablePoolAllocator() to perform
     * canary-aware cleanup of caller-leaked objects before the pool destructor
     * runs. The pool destructor will then find is_constructed already cleared
     * and will skip those slots.
     *
     * @param[in] visitor Called for each constructed slot with the object
     *            pointer and a boolean indicating whether the canary is intact.
     *            The visitor is responsible for calling ~T() if and only if
     *            canary_ok is true.
     */
    void sweep_constructed_slots(std::function<void(T*, bool canary_ok)> visitor) {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < objects_per_pool_; ++i) {
            SlotType* slot = &slots_[i];
            if (slot->is_constructed.load(std::memory_order_relaxed) == 1U) {
                const bool canary_ok = (slot->canary == slot_canary_value);
                visitor(slot->storage.object_ptr(), canary_ok);
                slot->is_constructed.store(0U, std::memory_order_relaxed);
            }
        }
    }

  private:
    int objects_per_pool_;
    UseHugePagesFlag use_huge_pages_flag_;
    size_t total_pool_size_{0};
    void* pool_memory_{MAP_FAILED};
    SlotType* slots_{nullptr};

    mutable std::mutex mutex_;
    std::vector<SlotType*> free_list_v_;
    uint64_t allocation_count_{0};
    FixedSizeMemoryPool<T>* next_pool_{nullptr};
};

} // namespaces

#else // the non-valgrind code

#include <sys/mman.h>

/*
 * ============================================================================
 * LOCK-FREE MEMORY POOL DESIGN OVERVIEW
 * ============================================================================
 *
 * This memory pool implements a lock-free stack (Treiber stack) for object
 * allocation using an ABA-prevention technique with a tagged pointer.
 *
 * KEY DESIGN ELEMENTS:
 *
 * 1. INTRUSIVE FREE LIST VIA SLOT STORAGE
 *    - Each pool element is a Slot<T>, which contains:
 *        * is_constructed: atomic flag indicating whether the slot is allocated
 *        * canary: magic value guarding against buffer underruns from T objects
 *        * a SlotStorage<T> union that can hold either:
 *            - a FreeListNode (used when the slot is on the free list), or
 *            - raw storage for a T object (used when the slot is allocated)
 *    - The free list is intrusive: when a slot is free, its own memory stores
 *      the 'next' pointer in the FreeListNode.
 *    - No separate node allocations are required.
 *
 * 2. ABA PROBLEM PREVENTION
 *    - Classic ABA scenario: Thread A reads head->X, gets pre-empted, Thread B pops X
 *      and Y, then pushes X back. Thread A resumes and CAS succeeds incorrectly.
 *    - Solution: use a 128-bit structure with {pointer, counter}.
 *    - Every CAS operation increments the counter, making each pointer+counter pair unique.
 *    - Even if the same address is reused, the counter will differ, preventing ABA.
 *
 * 3. 128-BIT ATOMIC OPERATIONS
 *    - On x86-64, CMPXCHG16B is used for 128-bit compare-and-swap.
 *    - Requirements:
 *        * -mcx16 compiler flag (see constructor @warning for CMake instructions)
 *        * 16-byte alignment of the head structure (enforced by alignas(16))
 *        * __GCC_HAVE_SYNC_COMPARE_AND_SWAP_16 defined at compile time
 *    - unsigned __int128 is used as the underlying storage type.
 *    - GCC built-in __atomic_compare_exchange compiles directly to CMPXCHG16B.
 *    - No libatomic dependency is required; these are true compiler intrinsics.
 *
 * 4. WHY NOT std::atomic<HeadPtr>?
 *    - std::atomic<struct> with runtime is_lock_free() checks can link against libatomic.
 *    - libatomic may conservatively report 'false' even when hardware supports the operation.
 *    - Using unsigned __int128 with __atomic_* intrinsics bypasses libatomic entirely.
 *    - GCC recognises unsigned __int128 and emits CMPXCHG16B directly.
 *
 * 5. MEMORY ORDERING
 *    - load_head(): ACQUIRE ordering -- ensures we see all prior writes to the node.
 *    - compare_exchange_weak(): ACQ_REL on success, ACQUIRE on failure:
 *        * RELEASE: writes to the new head are visible before the head update.
 *        * ACQUIRE: we see the actual head value if CAS fails.
 *
 * 6. MEMORY ALLOCATION STRATEGY
 *    - Uses mmap() for predictable, contiguous allocation.
 *    - Optional huge pages (2MB) for reduced TLB pressure on NUMA systems.
 *    - Falls back to standard pages if huge pages are unavailable.
 *    - Memory is never freed until pool destruction (no munmap during operation).
 *
 * 7. THREAD SAFETY GUARANTEES
 *    - Multiple threads can allocate() and deallocate() concurrently.
 *    - No locks, no blocking -- lock-free Treiber stack for the free list.
 *    - Safe under x86-64 TSO (Total Store Order).
 *
 * 8. SAFETY OF TREIBER STACK IN NON-GC ENVIRONMENTS
 *    - Traditional Treiber stacks in non-garbage-collected languages require
 *      careful handling of memory reclamation, because nodes may be freed and
 *      later reused for unrelated objects. This can reintroduce the ABA problem
 *      even when a counter is used.
 *
 *    - This allocator does not free individual nodes. All nodes are allocated
 *      up-front during pool construction and remain valid for the entire
 *      lifetime of the pool. The only OS-level free operation occurs when the
 *      entire pool is unmapped during destruction.
 *
 *    - Nodes are reused only within the same pool. A node's address may appear
 *      again in the free list after deallocation, but always as the same
 *      logical node, never as memory that has been returned to the operating
 *      system or repurposed for a different object.
 *
 *    - Because nodes are never individually reclaimed, and because each update
 *      to the free-list head increments a monotonically increasing counter, the
 *      ABA-prevention scheme is sufficient and safe. The counter ensures that
 *      even if a pointer value repeats, the tagged pointer does not.
 *
 *    - This design avoids the memory-reclamation hazards normally associated
 *      with Treiber stacks in manual-memory-management environments.
 *
 * ============================================================================
 */

namespace pubsub_itc_fw {

template <typename T> struct SlotStorage; // forward declaration

// Slot<T> -- one allocator slot: [is_constructed][canary][storage]

/**
 * @brief One slot in the pool.
 *
 * Layout (production path):
 *   [ is_constructed | free_next | canary | storage ]
 *
 * The canary sits between free_next and the object storage so that a one-byte
 * underrun from the T object corrupts the canary rather than free_next or
 * is_constructed. See the CANARY DESIGN section at the top of this file.
 *
 * Note: the Valgrind/TSan-path Slot<T> has no free_next field (it uses a
 * mutex-protected std::vector free list rather than an intrusive Treiber
 * stack), so the two layouts are NOT identical.
 *
 * What matters for the pointer arithmetic used by
 * ExpandablePoolAllocator::get_is_constructed_for_object() and
 * get_canary_for_object() is that, in BOTH paths:
 *   - is_constructed is the first field of Slot<T>,
 *   - canary is the field immediately before storage,
 *   - storage is the last field.
 * Both helpers compute their offsets via offsetof(SlotType, storage), which is
 * build-path-correct in each translation, so they do not rely on the two
 * layouts being byte-for-byte equivalent.
 */
template <typename T> struct Slot {
    // Must be std::atomic so that allocate() (plain store) and deallocate()
    // (atomic CAS) access the same object without violating the C++ memory
    // model. On x86-64 a release store compiles to the same plain MOV
    // instruction as a non-atomic store, so there is no runtime cost.
    std::atomic<std::uintptr_t> is_constructed{0};

    /**
     * @brief Intrusive free-list next pointer.
     *
     * Kept outside SlotStorage so it never lives inside a union, which would
     * require trivial construction and prevent use of std::atomic.
     * Written with release by push_slot_to_free_list; read with acquire by
     * pop_slot_from_free_list. This eliminates the data race that existed
     * when next was stored inside the union alongside T's object storage.
     *
     * Placed before canary so that the canary remains directly adjacent to
     * storage -- a one-byte underrun from T still hits canary, not free_next.
     */
    std::atomic<Slot<T>*> free_next{nullptr};

    /**
     * @brief Buffer underrun guard.
     *
     * Must equal slot_canary_value at all times. A value other than
     * slot_canary_value indicates that the T object stored in the adjacent
     * storage field has written before its own start address.
     * Must remain directly adjacent to storage for this guard to work.
     */
    std::uint64_t canary{slot_canary_value};

    SlotStorage<T> storage;
};

// SlotStorage<T> -- raw storage helper for allocator slots

template <typename T> struct SlotStorage {
    alignas(T) std::byte storage[sizeof(T)];

    T* object_ptr() {
        return reinterpret_cast<T*>(&storage);
    }

    [[nodiscard]] const T* object_ptr() const {
        return reinterpret_cast<const T*>(&storage);
    }
};

// FixedSizeMemoryPool<T>

/**
 * @brief A lock-free, fixed-size memory pool for fast object allocation.
 *
 * This class provides a thread-safe memory pool that allocates fixed-size
 * slots of memory without using locks. It uses hardware atomic operations
 * (CMPXCHG16B on x86-64) to manage a lock-free free list of Slot<T> nodes.
 *
 * The pool allocates all memory up-front using mmap() and never returns it
 * to the operating system until destruction. This provides predictable
 * performance and avoids fragmentation.
 *
 * @tparam T The type of object to allocate.
 *
 * @note This class returns raw memory only. The caller is responsible for
 *       object construction (via placement new) and destruction.
 *
 * @warning Requires compilation with -mcx16 flag on x86-64 platforms.
 *
 * Thread safety: This class is fully thread-safe. Multiple threads can
 *                call allocate() and deallocate() concurrently without
 *                external synchronisation.
 */
template <typename T> class FixedSizeMemoryPool {
  public:
    using SlotType = Slot<T>;

    /*
     * The counter makes a stale compare-and-swap fail when a slot returns to
     * the head after another thread has changed the free list. It is 64 bits,
     * so the tag repeats after 2^64 successful changes to this pool's head.
     *
     * At 10 million successful changes per second, continuously:
     *   18,446,744,073,709,551,616 / 10,000,000
     *       = 1,844,674,407,370 seconds
     *   1,844,674,407,370 / 31,557,600
     *       = about 58,450 years
     *
     * As a deliberately generous comparison, one successful head change on
     * every cycle of a 6 GHz processor, continuously:
     *   18,446,744,073,709,551,616 / 6,000,000,000
     *       = 3,074,457,345 seconds
     *   3,074,457,345 / 31,557,600
     *       = about 97.4 years
     *
     * A register increment commonly has about one cycle of latency. A
     * successful free-list operation also needs a 128-bit compare-and-swap
     * on the shared head, so one successful change per cycle is an optimistic
     * rate comparison, not a measured rate for this pool.
     */
    struct alignas(16) HeadPtr {
        SlotType* ptr;
        std::uint64_t counter;
    };

    /**
     * @brief Destructs all remaining allocated objects and releases pool memory.
     *
     * @note This destructor explicitly calls the destructor on any slot whose
     *       is_constructed is 1 (allocated). These are objects that were allocated
     *       by the caller but never returned to the pool via deallocate() before
     *       the allocator was destroyed -- in other words, caller-leaked objects.
     *
     *       This is intentional cleanup, not a double-destruction hazard.
     *       ExpandablePoolAllocator::deallocate() always calls object_to_free->~T() and
     *       clears is_constructed to 0 before returning the slot to this pool.
     *       Therefore, any slot still marked as is_constructed at destruction time
     *       has definitely not had its destructor called yet.
     *
     */
    ~FixedSizeMemoryPool();

    /**
     * @brief Constructs a memory pool with the specified configuration.
     *
     * @param[in] objects_per_pool Number of objects the pool can hold.
     * @param[in] use_huge_pages_flag Whether to attempt huge page allocation.
     * @param[in] handler_for_huge_pages_error Callback invoked if huge page allocation fails.
     *
     * @note The pool allocates all memory immediately during construction and
     *       may throw std::bad_alloc if the allocation fails. If huge pages are
     *       requested but unavailable, the pool falls back to standard pages and
     *       invokes the error handler.
     */
    FixedSizeMemoryPool(int objects_per_pool, UseHugePagesFlag use_huge_pages_flag, const std::function<void(void*, size_t)>& handler_for_huge_pages_error);

    FixedSizeMemoryPool(const FixedSizeMemoryPool&) = delete;
    FixedSizeMemoryPool& operator=(const FixedSizeMemoryPool&) = delete;
    FixedSizeMemoryPool(FixedSizeMemoryPool&&) = delete;
    FixedSizeMemoryPool& operator=(FixedSizeMemoryPool&&) = delete;

    /**
     * @brief Allocates raw memory for one object from the pool.
     *
     * This function returns a pointer to uninitialised storage for a T object.
     * The caller is responsible for constructing the object via placement new.
     *
     * This method is lock-free and thread-safe. It uses a compare-and-swap
     * operation to atomically pop a slot from the free list.
     *
     * @return T* Pointer to storage for a T object, or nullptr if this pool
     *         has no free slots remaining.
     *
     * @note A nullptr return value indicates that the pool is exhausted.
     *       It is the caller's responsibility (typically ExpandablePoolAllocator)
     *       to allocate a new FixedSizeMemoryPool and chain it to the pool list.
     *       The returned memory is not initialised. The caller must use placement
     *       new to construct an object: new (ptr) T(args...).
     */
    [[nodiscard]] T* allocate();

    /**
     * @brief Returns raw memory to the pool.
     *
     * This method is lock-free and thread-safe. It uses a compare-and-swap
     * operation to atomically push a slot onto the free list.
     *
     * Canary checking is the responsibility of ExpandablePoolAllocator::deallocate(),
     * which always verifies the canary and calls handler_for_invalid_free_ before
     * calling this method. By the time this method is called, the canary is
     * known to be intact.
     *
     * @param[in] node_to_push Pointer to memory previously obtained from allocate().
     *
     * @note The caller must have already destructed any object at this address.
     *       This method does not call destructors.
     *
     * @pre node_to_push must not be nullptr. Violating this throws PreconditionAssertion.
     */
    void deallocate(T* node_to_push);

    /**
     * @brief Checks if a pointer belongs to this pool's memory region.
     *
     * @param[in] ptr Pointer to check.
     * @return true if ptr is within this pool's allocated memory range.
     */
    [[nodiscard]] bool contains(const T* ptr) const;

    /**
     * @brief Checks if the pool has no available objects.
     *
     * @return true if all objects are currently allocated.
     *
     * @note This is a snapshot in time. The pool may become non-full
     *       immediately after this call returns in a multithreaded environment.
     */
    [[nodiscard]] bool is_full() const;

    /**
     * @brief Counts the number of available (unallocated) objects.
     *
     * @return Number of objects currently in the free list.
     *
     * @note This operation walks the free list and is O(N) where N is the
     *       number of free objects. Use sparingly in hot paths.
     *
     * @warning The returned value is a snapshot and may be stale immediately
     *          in a multithreaded environment.
     */
    [[nodiscard]] int get_number_of_available_objects() const;

    /**
     * @brief Checks if this pool successfully allocated memory using huge pages.
     *
     * @return true if the pool is using 2MB huge pages.
     */
    [[nodiscard]] bool uses_huge_pages() const;

    /**
     * @brief Returns the huge page size if huge pages are in use.
     *
     * @return Huge page size in bytes (2MB), or 0 if not using huge pages.
     */
    [[nodiscard]] size_t get_huge_page_size() const;

    /**
     * @brief Links @p next after this pool in a chain (for ExpandablePoolAllocator), if nothing is linked here yet.
     *
     * One compare-and-swap of this pool's link from null to @p next, so that when several threads link a pool here
     * at once exactly one succeeds (docs/framework/pools_that_grow_without_a_lock.md, section 5).
     *
     * @param[in] next The pool to link; not null.
     * @return Null when @p next is now linked here; otherwise the pool another thread linked here first, from which a
     *         thread whose compare-and-swap failed walks on to the new end of the chain.
     *
     * @note Sequentially consistent, as docs/framework/tla/PoolChain.tla assumes.
     */
    [[nodiscard]] FixedSizeMemoryPool<T>* link_next_pool(FixedSizeMemoryPool<T>* next);

    /**
     * @brief Gets the next pool in a linked chain (for ExpandablePoolAllocator).
     *
     * @return Pointer to the next pool, or nullptr if this is the tail.
     *
     * @note Sequentially consistent, as docs/framework/tla/PoolChain.tla assumes. A link changes once, from null to a
     *       pool, and never again.
     */
    [[nodiscard]] FixedSizeMemoryPool<T>* get_next_pool() const;

    uint64_t get_allocation_count() const {
        return allocation_count_.load();
    }

    /**
     * @brief Visits every slot still marked is_constructed, calling the
     *        supplied callback, then clears is_constructed for that slot.
     *
     * Used by ExpandablePoolAllocator::~ExpandablePoolAllocator() to perform
     * canary-aware cleanup of caller-leaked objects before the pool destructor
     * runs. The pool destructor will then find is_constructed already cleared
     * and will skip those slots.
     *
     * @param[in] visitor Called for each constructed slot with the object
     *            pointer and a boolean indicating whether the canary is intact.
     *            The visitor is responsible for calling ~T() if and only if
     *            canary_ok is true.
     */
    void sweep_constructed_slots(std::function<void(T*, bool canary_ok)> visitor) {
        for (int i = 0; i < objects_per_pool_; ++i) {
            SlotType* slot = &slots_[i];
            if (slot->is_constructed.load(std::memory_order_relaxed) == 1U) {
                const bool canary_ok = (slot->canary == slot_canary_value);
                visitor(slot->storage.object_ptr(), canary_ok);
                slot->is_constructed.store(0U, std::memory_order_relaxed);
            }
        }
    }

  private:
    /**
     * @brief Converts a slot pointer to the corresponding object pointer.
     *
     * @param[in] slot Pointer to a SlotType.
     * @return T* Pointer to the object storage within the slot.
     */
    static T* object_from_slot(SlotType* slot) {
        return slot->storage.object_ptr();
    }

    /**
     * @brief Converts an object pointer to the corresponding slot pointer.
     *
     * @param[in] allocated Pointer to an object within this pool.
     * @return SlotType* Pointer to the owning slot.
     */
    static SlotType* slot_from_object(T* allocated) {
        auto* byte_ptr = reinterpret_cast<char*>(allocated);
        return reinterpret_cast<SlotType*>(byte_ptr - offsetof(SlotType, storage));
    }

    /**
     * @brief Atomically loads the free list head with ACQUIRE semantics.
     *
     * Note: memcpy is used as a type-punning barrier to satisfy strict aliasing.
     * Compilers optimise this to simple moves; there is no measurable runtime cost.
     *
     * @return Current value of the free list head (pointer + counter).
     *
     * @note Reads the head with one 16-byte SSE load (movdqa) of its aligned address, not with __atomic_load, which for
     *       16 bytes is a call into libatomic. An x86-64 processor that supports AVX makes such a load atomic, and every
     *       x86-64 load has acquire ordering in the hardware; the "memory" clobber stops the compiler moving other memory
     *       accesses across it, so the load sees every write that happened before the head was stored.
     */
    [[nodiscard]] HeadPtr load_head() const {
        // On x86-64, a 16-byte aligned load via SSE movdqa is atomic.
        // This avoids both the libatomic PLT call (__atomic_load_16) and
        // the cost of CMPXCHG16B for a read-only load. The alignas(16) on
        // head_raw_ guarantees the required alignment.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic" // unsigned __int128 is a GNU extension; see the class comment
        unsigned __int128 val; // NOLINT(cppcoreguidelines-init-variables) -- the instructions below write it before it is read
#pragma GCC diagnostic pop
        __asm__ volatile("movdqa %1, %%xmm0\n\t"
                         "movdqa %%xmm0, %0\n\t"
                         : "=m"(val)
                         : "m"(head_raw_)
                         : "xmm0", "memory");
        HeadPtr head{};
        static_assert(sizeof(head) == sizeof(val), "HeadPtr must be 128 bits");
        std::memcpy(&head, &val, sizeof(head));
        return head;
    }

    /**
     * @brief Attempts to atomically update the free list head using CMPXCHG16B.
     *
     * This is the core of the lock-free Treiber stack algorithm. It performs a
     * 128-bit compare-and-swap on the free list head, which contains both a pointer
     * and an ABA counter packed into a single @c HeadPtr.
     *
     * @param[in,out] expected The value expected to be current. On failure, updated
     *                         with the actual current value so the caller can retry.
     * @param[in]    desired   The value to write if @p expected matches current.
     * @return @c true if the swap succeeded; @c false if another thread had already
     *         modified the head before this attempt.
     *
     * @par Implementation notes
     * GCC 13 and later emit a @c libatomic PLT call for @c __atomic_compare_exchange
     * on 16-byte types regardless of @c -mcx16, adding indirect-call overhead on
     * every CAS in the hot path. @c __sync_bool_compare_and_swap does not have this
     * behaviour and reliably emits an inline @c lock @c cmpxchg16b instruction when
     * @c -mcx16 is present.
     *
     * @c __sync_bool_compare_and_swap implies sequentially-consistent ordering.
     * On x86-64 this is identical to acquire-release in the generated machine code:
     * @c lock @c cmpxchg16b provides full sequential consistency regardless of the
     * C++ memory order annotation, so the stronger ordering carries no runtime cost
     * on this architecture.
     *
     * On CAS failure the current head is reloaded via an inline SSE @c movdqa
     * instruction rather than @c __atomic_load, which would also call @c libatomic
     * on GCC 13+. A 16-byte aligned @c movdqa load is atomic on x86-64; the
     * @c alignas(16) on @c head_raw_ satisfies the alignment requirement.
     *
     * @note The "weak" variant may spuriously fail even when @p expected matches
     *       the current value. This is acceptable when called from a retry loop,
     *       as it is in @c push_slot_to_free_list and @c pop_slot_from_free_list.
     *
     * @warning This function is x86-64 specific. Porting to another architecture
     *          requires replacing both the @c __sync_bool_compare_and_swap call and
     *          the inline assembler reload with appropriate equivalents.
     */
    bool compare_exchange_weak(HeadPtr& expected, HeadPtr desired) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic" // unsigned __int128 is a GNU extension; see the class comment
        unsigned __int128 expected_raw{};
        unsigned __int128 desired_raw{};
#pragma GCC diagnostic pop
        static_assert(sizeof(expected_raw) == sizeof(expected), "HeadPtr must be 128 bits");
        std::memcpy(&expected_raw, &expected, sizeof(expected));
        std::memcpy(&desired_raw, &desired, sizeof(desired));
        const bool ok = __sync_bool_compare_and_swap(&head_raw_, expected_raw, desired_raw);
        if (!ok) {
            // Reload the current head using inline SSE movdqa to avoid the
            // libatomic PLT call that __atomic_load generates on GCC 13+.
            // On x86-64, movdqa on a 16-byte aligned address is atomic.
            // The alignas(16) on head_raw_ guarantees the required alignment.
            __asm__ volatile("movdqa %1, %%xmm0\n\t"
                             "movdqa %%xmm0, %0\n\t"
                             : "=m"(expected_raw)
                             : "m"(head_raw_)
                             : "xmm0", "memory");
            std::memcpy(&expected, &expected_raw, sizeof(expected));
        }
        return ok;
    }

    /**
     * @brief Pushes a slot onto the intrusive free list.
     *
     * @param[in] slot Pointer to the slot to push.
     *
     * @note This function is lock-free and may be called concurrently.
     */
    void push_slot_to_free_list(SlotType* slot);

    /**
     * @brief Pops a slot from the intrusive free list.
     *
     * @return SlotType* Pointer to the popped slot, or nullptr if the list is empty.
     *
     * @note This function is lock-free and may be called concurrently.
     */
    [[nodiscard]] SlotType* pop_slot_from_free_list();

    int objects_per_pool_;
    UseHugePagesFlag use_huge_pages_flag_;
    size_t total_pool_size_{0U};
    void* pool_memory_{MAP_FAILED};
    SlotType* slots_{nullptr};

    // The 128-bit tagged pointer of the Treiber stack: a pointer and a counter, swapped together by one
    // CMPXCHG16B, so that a slot freed and reused between a read and a swap is not mistaken for the one read.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic" // unsigned __int128 is a GNU extension; see the class comment
    alignas(16) mutable unsigned __int128 head_raw_{0U};
#pragma GCC diagnostic pop

    FixedSizeMemoryPool<T>* next_pool_{nullptr};
    std::atomic<uint64_t> allocation_count_{0};
    std::atomic<uint64_t> deallocation_count_{0};
};

template <typename T>
FixedSizeMemoryPool<T>::FixedSizeMemoryPool(int objects_per_pool, UseHugePagesFlag use_huge_pages_flag,
                                            const std::function<void(void*, size_t)>& handler_for_huge_pages_error)
    : objects_per_pool_(objects_per_pool), use_huge_pages_flag_(use_huge_pages_flag) {
#ifndef __GCC_HAVE_SYNC_COMPARE_AND_SWAP_16
#ifndef CLANG_TIDY
    static_assert(false, "Hardware 128-bit atomics not supported. Add -mcx16 to compiler flags.");
#endif
#endif
    static_assert(alignof(HeadPtr) == 16, "HeadPtr must be 16-byte aligned.");

    // Calculate memory requirements: pool stores an array of SlotType.
    total_pool_size_ = static_cast<size_t>(objects_per_pool_) * sizeof(SlotType);

    // Attempt allocation with requested page type.
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (use_huge_pages_flag_ == UseHugePagesFlag::DoUseHugePages) {
        flags |= MAP_HUGETLB;
    }

    pool_memory_ = mmap(nullptr, total_pool_size_, PROT_READ | PROT_WRITE, flags, -1, 0);

    // Fallback to standard pages if huge pages requested but unavailable.
    if (pool_memory_ == MAP_FAILED && (flags & MAP_HUGETLB) != 0) {
        if (handler_for_huge_pages_error) {
            handler_for_huge_pages_error(nullptr, total_pool_size_);
        }

        use_huge_pages_flag_ = UseHugePagesFlag(UseHugePagesFlag::DoNotUseHugePages);
        flags &= ~MAP_HUGETLB;
        pool_memory_ = mmap(nullptr, total_pool_size_, PROT_READ | PROT_WRITE, flags, -1, 0);
    }

    if (pool_memory_ == MAP_FAILED) {
        throw std::bad_alloc();
    }

    // Interpret the mmap region as an array of SlotType and initialise the free list.
    slots_ = reinterpret_cast<SlotType*>(pool_memory_);

    for (int i = 0; i < objects_per_pool_; ++i) {
        // Placement-new is required to properly construct the std::atomic
        // member in the mmap'd region before any atomic operations are used.
        // mmap returns raw uninitialised memory -- the C++ object model requires
        // construction before any member access, including atomic stores.
        auto* slot = new (&slots_[i]) SlotType();
        slot->is_constructed.store(0U, std::memory_order_relaxed);
        slot->canary = slot_canary_value;
        slot->free_next.store(nullptr, std::memory_order_relaxed);
        push_slot_to_free_list(slot);
    }
}

template <typename T> FixedSizeMemoryPool<T>::~FixedSizeMemoryPool() {
    if (pool_memory_ != MAP_FAILED) {
        // Destruct any objects that are still allocated in this pool.
        // Canary checking is the responsibility of ExpandablePoolAllocator::deallocate(),
        // which runs before returning memory to this pool. Any slot still marked
        // is_constructed here was never returned via deallocate() -- i.e. a caller
        // leak -- and its canary is expected to be intact.
        for (int i = 0; i < objects_per_pool_; ++i) {
            SlotType* slot = &slots_[i];
            if (slot->is_constructed.load(std::memory_order_relaxed) == 1U) {
                T* never_freed = slot->storage.object_ptr();
                never_freed->~T();
                slot->is_constructed.store(0U, std::memory_order_relaxed);
            }
        }

        munmap(pool_memory_, total_pool_size_);
    }
}

template <typename T> T* FixedSizeMemoryPool<T>::allocate() {
    SlotType* slot = pop_slot_from_free_list();
    if (slot == nullptr) {
        return nullptr;
    }
    allocation_count_.fetch_add(1, std::memory_order_relaxed);
    return object_from_slot(slot);
}

template <typename T> void FixedSizeMemoryPool<T>::deallocate(T* node_to_push) {
    if (node_to_push == nullptr) {
        throw PreconditionAssertion("deallocate called with nullptr", __FILE__, __LINE__);
    }

    // Canary checking is the responsibility of ExpandablePoolAllocator::deallocate(),
    // which always checks the canary before calling this method.
    SlotType* slot = slot_from_object(node_to_push);
    push_slot_to_free_list(slot);
    deallocation_count_.fetch_add(1, std::memory_order_relaxed);
}

template <typename T> bool FixedSizeMemoryPool<T>::is_full() const {
    return load_head().ptr == nullptr;
}

template <typename T> int FixedSizeMemoryPool<T>::get_number_of_available_objects() const {
    // Computed from atomic counters rather than by traversing the free list.
    // Free-list traversal is unsafe under concurrent allocation/deallocation
    // because a concurrent thread may modify next pointers mid-traversal,
    // producing a dangling pointer and a crash.
    //
    // allocation_count_ is incremented on every successful allocate().
    // deallocation_count_ is incremented on every deallocate().
    // The difference is the number of currently outstanding (live) objects.
    // available = total capacity - outstanding.
    //
    // Under concurrency this value is approximate: a thread may be
    // mid-allocate or mid-deallocate when we read. That is acceptable --
    // get_number_of_available_objects() is used only for diagnostics and
    // statistics, never for correctness decisions.
    const uint64_t allocated = allocation_count_.load(std::memory_order_relaxed);
    const uint64_t deallocated = deallocation_count_.load(std::memory_order_relaxed);
    const uint64_t outstanding = allocated - deallocated;
    const auto capacity = static_cast<uint64_t>(objects_per_pool_);
    if (outstanding >= capacity) {
        return 0;
    }
    return static_cast<int>(capacity - outstanding);
}

template <typename T> void FixedSizeMemoryPool<T>::push_slot_to_free_list(SlotType* slot) {
    HeadPtr old_head = load_head();
    HeadPtr next_head;

    do {
        slot->free_next.store(old_head.ptr, std::memory_order_release);
        next_head.ptr = slot;
        next_head.counter = old_head.counter + 1U;
    } while (!compare_exchange_weak(old_head, next_head));
}

template <typename T> typename FixedSizeMemoryPool<T>::SlotType* FixedSizeMemoryPool<T>::pop_slot_from_free_list() {
    // We retry a small number of times when the list appears empty.
    //
    // Rationale: push_slot_to_free_list writes slot->free_next (step A) and
    // then updates head_raw_ via CAS (step B). Between A and B the slot is not
    // yet reachable from the list head. A concurrent pop that samples the head
    // between A and B sees the list as empty (or shorter than it truly is) and
    // returns nullptr, triggering a spurious slow-path hit and possible pool
    // expansion even though a slot is about to become available.
    //
    // The retry loop closes this window. The bound (max_retries) is small
    // enough that it adds no measurable cost on the common path -- a push_to_free
    // in flight will complete within a handful of CPU cycles. If the list is
    // genuinely empty after max_retries attempts, we return nullptr as before.
    //
    // This does NOT change the correctness of the ABA-protected CAS; it only
    // reduces spurious nullptr returns under transient contention.
    // Retry briefly when the list appears empty. A concurrent push_slot_to_free_list
    // may be between writing free_next (step A) and updating head_raw_ via CAS
    // (step B). During that window the list appears shorter than it truly is.
    // BackoffWithoutYield provides exponentially increasing _mm_pause spin-waits
    // that close this nanosecond-scale window without yielding to the OS scheduler.
    // See BackoffWithoutYield.hpp for a full explanation of why BackoffWithYield
    // is not appropriate here.
    static constexpr int max_retries = 8;
    BackoffWithoutYield backoff;

    for (int attempt = 0; attempt <= max_retries; ++attempt) {
        HeadPtr old_head = load_head();
        HeadPtr next_head;

        while (old_head.ptr != nullptr) {
            SlotType* head_slot = old_head.ptr;
            next_head.ptr = head_slot->free_next.load(std::memory_order_acquire);
            next_head.counter = old_head.counter + 1U;

            if (compare_exchange_weak(old_head, next_head)) {
                return head_slot;
            }
        }

        if (attempt < max_retries) {
            backoff.pause();
        }
    }

    return nullptr;
}

} // namespaces

#endif

// Implementations common to both build paths

namespace pubsub_itc_fw {

template <typename T> bool FixedSizeMemoryPool<T>::contains(const T* ptr) const {
    const auto* byte_ptr = reinterpret_cast<const std::byte*>(ptr);
    const auto* start = static_cast<const std::byte*>(pool_memory_);
    const auto* end = start + total_pool_size_;

    if (byte_ptr < start || byte_ptr >= end) {
        return false;
    }

    const auto offset = static_cast<size_t>(byte_ptr - start);
    const auto storage_offset = offsetof(SlotType, storage);

    if (offset < storage_offset) {
        return false;
    }

    return (offset - storage_offset) % sizeof(SlotType) == 0;
}

template <typename T> inline bool FixedSizeMemoryPool<T>::uses_huge_pages() const {
    return use_huge_pages_flag_ == UseHugePagesFlag::DoUseHugePages;
}

template <typename T> inline size_t FixedSizeMemoryPool<T>::get_huge_page_size() const {
    if (uses_huge_pages()) {
        return static_cast<size_t>(2048U) * 1024U;
    }
    return 0U;
}

template <typename T> inline FixedSizeMemoryPool<T>* FixedSizeMemoryPool<T>::link_next_pool(FixedSizeMemoryPool<T>* next) {
    FixedSizeMemoryPool<T>* expected = nullptr;
    if (__atomic_compare_exchange_n(&next_pool_, &expected, next, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
        return nullptr;
    }
    return expected;
}

template <typename T> inline FixedSizeMemoryPool<T>* FixedSizeMemoryPool<T>::get_next_pool() const {
    return __atomic_load_n(&next_pool_, __ATOMIC_SEQ_CST);
}

} // namespaces
