#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <type_traits>
#include <utility>

/** @ingroup queue_subsystem */

#ifdef VALGRIND_BUILD
#include <deque>
#include <mutex>
#endif

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ExpandablePoolAllocator.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>

namespace pubsub_itc_fw {

/**
 * @brief What a queue does with an element it drops without the consumer taking it: nothing.
 *
 * A queue drops the elements it is given while it is shutting down, and those it still holds when it is destroyed (and,
 * in the Valgrind build, those it holds when it shuts down). An element type that owns something which would then be
 * lost declares a function of this name for its own type, beside the type, and the queue finds that one by
 * argument-dependent lookup instead of this. EventMessage does, to free the object a message made by carry() points at.
 *
 * @param[in,out] element The element being dropped.
 */
template <typename T> void discarded_by_queue([[maybe_unused]] T& element) {}

#ifdef VALGRIND_BUILD

/**
 * @brief Valgrind-compatible MPSC queue using mutex.
 *
 * In Valgrind builds (VALGRIND_BUILD defined), we use a simple mutex-protected std::deque
 * instead of lock-free atomics. This allows Valgrind's tools (Helgrind, DRD)
 * to properly analyze the code without getting confused by lock-free algorithms.
 * ThreadSanitizer builds use the lock-free queue below, which ThreadSanitizer checks.
 */
template <typename T> class LockFreeMessageQueue {
    static_assert(std::is_move_constructible_v<T>, "LockFreeMessageQueue requires a move-constructible element type.");

  public:
    ~LockFreeMessageQueue() {
        shutdown();
    }

    LockFreeMessageQueue(const LockFreeMessageQueue&) = delete;
    LockFreeMessageQueue& operator=(const LockFreeMessageQueue&) = delete;
    LockFreeMessageQueue(LockFreeMessageQueue&&) = delete;
    LockFreeMessageQueue& operator=(LockFreeMessageQueue&&) = delete;

    LockFreeMessageQueue(const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config)
        : queue_configuration_(queue_config), allocator_configuration_(allocator_config) {}

    void shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (shutting_down_) {
            return;
        }
        shutting_down_ = true;
        for (T& element : queue_) {
            discarded_by_queue(element);
        }
        queue_.clear();
    }

    template <typename... Args> void enqueue(Args&&... args) {
        std::lock_guard<std::mutex> lock(mutex_);

        if (shutting_down_) {
            T refused(std::forward<Args>(args)...);
            discarded_by_queue(refused);
            return;
        }

        queue_.emplace_back(std::forward<Args>(args)...);

        int current_size = static_cast<int>(queue_.size());
        if (queue_configuration_.gone_above_high_watermark_handler && current_size >= queue_configuration_.high_watermark && !is_high_watermark_breached_) {
            is_high_watermark_breached_ = true;
            queue_configuration_.gone_above_high_watermark_handler(queue_configuration_.for_client_use);
        }
    }

    [[nodiscard]] std::optional<T> dequeue() {
        std::lock_guard<std::mutex> lock(mutex_);

        if (queue_.empty()) {
            return std::nullopt;
        }

        T value = std::move(queue_.front());
        queue_.pop_front();

        int current_size = static_cast<int>(queue_.size());
        if (queue_configuration_.gone_below_low_watermark_handler && current_size < queue_configuration_.low_watermark && is_high_watermark_breached_) {
            is_high_watermark_breached_ = false;
            queue_configuration_.gone_below_low_watermark_handler(queue_configuration_.for_client_use);
        }

        return value;
    }

    bool empty() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return queue_.empty();
    }

    /**
     * @brief How many elements the queue holds.
     *
     * The same accessor the lock-free implementation offers, so that a caller compiled for
     * Valgrind sees the same interface. See that implementation for what the number means to
     * a consumer reading it while producers are running.
     */
    [[nodiscard]] int size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return static_cast<int>(queue_.size());
    }

    /// The queue in this build holds its messages in a std::deque, not in pools, so it never adds a pool.
    [[nodiscard]] uint64_t pools_added() const {
        return 0;
    }

  private:
    mutable std::mutex mutex_;
    std::deque<T> queue_;
    QueueConfiguration queue_configuration_;
    AllocatorConfiguration allocator_configuration_;
    bool shutting_down_{false};
    bool is_high_watermark_breached_{false};
};

#else // !VALGRIND_BUILD

/**
 * @brief Lock-free MPSC queue using Vyukov's algorithm.
 *
 * This queue is owned by a single consumer thread and may have multiple
 * producers. Nodes are allocated from an ExpandablePoolAllocator<Node>.
 *
 * @tparam T Must be move-constructible.
 */
// The padding the analyser reports is deliberate: head_, which producers write, and tail_, which the consumer writes,
// each start a cache line of their own, so that a producer and the consumer do not slow each other down.
// NOLINTNEXTLINE(clang-analyzer-optin.performance.Padding)
template <typename T> class LockFreeMessageQueue {
    static_assert(std::is_move_constructible_v<T>, "LockFreeMessageQueue requires a move-constructible element type.");

  private:
    struct Node {
        std::atomic<Node*> next_;
        alignas(T) std::byte data_storage_[sizeof(T)];
        bool has_data_{false};

        ~Node() {
            if (has_data_) {
                reinterpret_cast<T*>(data_storage_)->~T();
            }
        }

        Node() : next_(nullptr) {}

        T& data() {
            return *reinterpret_cast<T*>(data_storage_);
        }
    };

  public:
    ~LockFreeMessageQueue() {
        shutdown();
        discard_remaining();
    }

    LockFreeMessageQueue(const LockFreeMessageQueue&) = delete;
    LockFreeMessageQueue& operator=(const LockFreeMessageQueue&) = delete;
    LockFreeMessageQueue(LockFreeMessageQueue&&) = delete;
    LockFreeMessageQueue& operator=(LockFreeMessageQueue&&) = delete;

    /**
     * @brief Constructs a queue using the provided configuration objects.
     */
    LockFreeMessageQueue(QueueConfiguration queue_config, AllocatorConfiguration allocator_config)
        : stub_()
        , head_(&stub_)
        , tail_(&stub_)
        , queue_configuration_(std::move(queue_config))
        , allocator_configuration_(std::move(allocator_config))
        , node_allocator_(allocator_configuration_.pool_name, allocator_configuration_.objects_per_pool, allocator_configuration_.initial_pools,
                          allocator_configuration_.expansion_threshold_hint, allocator_configuration_.handler_for_pool_exhausted,
                          allocator_configuration_.handler_for_invalid_free, allocator_configuration_.handler_for_huge_pages_error,
                          allocator_configuration_.use_huge_pages_flag)
        , size_{0} {
        stub_.next_.store(nullptr, std::memory_order_relaxed);
    }

    /**
     * @brief Initiates shutdown and drains all remaining messages.
     */
    void shutdown() {
        bool expected = false;
        if (!shutting_down_.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
            return;
        }

        // After this point, enqueue() becomes a no-op and producers
        // will silently drop messages. The single consumer thread
        // remains responsible for draining any remaining items via
        // dequeue(), preserving the MPSC contract.
    }

    /**
     * @brief Enqueues an element. Never fails unless shutting down.
     */
    template <typename... Args> void enqueue(Args&&... args) {
        if (shutting_down_.load(std::memory_order_acquire)) {
            T refused(std::forward<Args>(args)...);
            discarded_by_queue(refused);
            return;
        }

        Node* node = node_allocator_.allocate(); // guaranteed non-null

        node->has_data_ = true;
        new (node->data_storage_) T(std::forward<Args>(args)...);
        node->next_.store(nullptr, std::memory_order_relaxed);

        Node* prev_head = head_.exchange(node, std::memory_order_acq_rel);

        // This is just used by a unit test to explore priority inversion.
        if (test_stall_callback_) {
            test_stall_callback_();
        }

        prev_head->next_.store(node, std::memory_order_release);

        const int current_size = ++size_;
        if (queue_configuration_.gone_above_high_watermark_handler && current_size >= queue_configuration_.high_watermark &&
            !is_high_watermark_breached_.exchange(true)) {
            queue_configuration_.gone_above_high_watermark_handler(queue_configuration_.for_client_use);
        }
    }

    /**
     * @brief Dequeues an element. Only the consumer thread may call this.
     */
    [[nodiscard]] std::optional<T> dequeue() {
        Node* tail = tail_;
        Node* next = tail->next_.load(std::memory_order_acquire);

        if (tail == &stub_) {
            if (next == nullptr) {
                return std::nullopt;
            }
            tail_ = next;
            tail = next;
            next = next->next_.load(std::memory_order_acquire);
        }

        if (next != nullptr) {
            std::optional<T> result{std::move(tail->data())};
            // The message was moved out, but the object it was moved from still lives in the node and must be
            // destroyed: the node's own destructor skips it once has_data_ is false.
            tail->data().~T();
            tail->has_data_ = false;
            tail_ = next;
            node_allocator_.deallocate(tail);

            const int current_size = --size_;
            if (queue_configuration_.gone_below_low_watermark_handler && current_size < queue_configuration_.low_watermark &&
                is_high_watermark_breached_.exchange(false)) {
                queue_configuration_.gone_below_low_watermark_handler(queue_configuration_.for_client_use);
            }
            return result;
        }

        Node* head = head_.load(std::memory_order_acquire);
        if (tail != head) {
            return std::nullopt;
        }

        enqueue_stub_();
        next = tail->next_.load(std::memory_order_acquire);

        if (next != nullptr) {
            std::optional<T> result{std::move(tail->data())};
            // The message was moved out, but the object it was moved from still lives in the node and must be
            // destroyed: the node's own destructor skips it once has_data_ is false.
            tail->data().~T();
            tail->has_data_ = false;
            tail_ = next;
            node_allocator_.deallocate(tail);

            const int current_size = --size_;
            if (queue_configuration_.gone_below_low_watermark_handler && current_size < queue_configuration_.low_watermark &&
                is_high_watermark_breached_.exchange(false)) {
                queue_configuration_.gone_below_low_watermark_handler(queue_configuration_.for_client_use);
            }
            return result;
        }

        return std::nullopt;
    }

    /**
     * @brief How many elements the queue holds.
     *
     * The count the watermark handlers already maintain: incremented on every push and
     * decremented on every pop, so reading it costs one relaxed load and adds no sharing
     * that the pop path was not causing anyway.
     *
     * **It is a snapshot, not a guarantee.** Producers run concurrently, so by the time the
     * caller acts on the number it may already be wrong. That is not a defect here, because
     * the use it is written for is measurement: the consumer reads it just after taking a
     * message off, and records how many were still waiting behind that one. Relaxed ordering
     * is therefore right -- there is nothing to synchronise with, only a count to sample.
     *
     * Do not use it to decide whether a dequeue will succeed; `empty()` and the return of
     * `dequeue()` answer that without racing.
     */
    [[nodiscard]] int size() const {
        return size_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Checks if the queue is empty.
     */
    [[nodiscard]] bool empty() const {
        // The node the consumer takes from next holds a message not yet taken, unless it is the stub:
        // dequeue() moves tail_ only onto a node whose message is still to be taken, or onto the stub.
        // So the queue is empty only when tail_ is the stub and nothing follows it. A node other than
        // the stub with nothing after it is the last message, waiting, not an empty queue (BUG-0170).
        Node* tail = tail_;
        if (tail != &stub_) {
            return false;
        }
        return tail->next_.load(std::memory_order_acquire) == nullptr;
    }

    // Called by enqueue() after it has made its node the head and before it links the previous head to that node. A unit
    // test sets it to hold a producer at that point, and checks that while it is held a consumer can take neither its
    // message nor any message a second producer enqueues after it, and that once it is let go both arrive, in order.
    // Nothing else sets it, and it is public so that the test can.
    // NOLINTNEXTLINE(cppcoreguidelines-non-private-member-variables-in-classes,misc-non-private-member-variables-in-classes)
    std::function<void()> test_stall_callback_;

    /// How many pools the queue's node allocator has added since it was made, beyond those it started with. Any above
    /// zero means the queue held more messages at once than it was sized for (docs/framework/pools_that_grow_without_a_lock.md,
    /// section 4). Callable from any thread.
    [[nodiscard]] uint64_t pools_added() const {
        return node_allocator_.get_behaviour_statistics().expansion_events;
    }

  private:
    // For the destructor: hands each element still held to discarded_by_queue(). It walks the nodes from the tail,
    // which holds the oldest element unless it is the stub, along their links; a node holds an element when has_data_
    // says so. It does not use dequeue(), which calls the watermark handlers, because they belong to the queue's owner,
    // which may be part way through being destroyed. Only the destructor calls it, when no thread uses the queue.
    void discard_remaining() {
        Node* node = tail_;
        while (node != nullptr) {
            Node* const next = node->next_.load(std::memory_order_acquire);
            if (node->has_data_) {
                discarded_by_queue(node->data());
            }
            node = next;
        }
    }

    void enqueue_stub_() {
        stub_.next_.store(nullptr, std::memory_order_relaxed);
        Node* prev_head = head_.exchange(&stub_, std::memory_order_acq_rel);
        prev_head->next_.store(&stub_, std::memory_order_release);
    }

    static constexpr size_t cache_line_size_ = 64;

    /**
     * @brief Permanent dummy node required by the Vyukov MPSC queue algorithm.
     *
     * The queue is implemented as a singly-linked list with multiple producers
     * and a single consumer. A permanent dummy node (the "stub") anchors the list
     * so that the queue is never structurally empty:
     *
     *     head_ --> stub_ --> first real node --> ...
     *     tail_ ------------------------------------^
     *
     * Invariants provided by the stub:
     *   - head_ and tail_ always point to valid nodes; neither is ever nullptr.
     *   - Producers always append to a well-formed list without needing empty-queue
     *     special cases.
     *   - The consumer always pops from stub_.next_, never from head_ itself.
     *   - The stub is never allocated from, or returned to, the memory pool; its
     *     address is stable for the lifetime of the queue.
     *
     * These invariants eliminate empty/non-empty transition races and simplify the
     * lock-free enqueue/dequeue logic. The stub must be constructed before head_
     * and tail_ are initialised.
     */
    Node stub_;

    alignas(cache_line_size_) std::atomic<Node*> head_;
    alignas(cache_line_size_) Node* tail_;

    QueueConfiguration queue_configuration_;
    AllocatorConfiguration allocator_configuration_;
    ExpandablePoolAllocator<Node> node_allocator_;

    std::atomic<int> size_{0};
    std::atomic<bool> is_high_watermark_breached_{false};
    std::atomic<bool> shutting_down_{false};
};

#endif // check for is or is not VALGRIND_BUILD

} // namespaces
