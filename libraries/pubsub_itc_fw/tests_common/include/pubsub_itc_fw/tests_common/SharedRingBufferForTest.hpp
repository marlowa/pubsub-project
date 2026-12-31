#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <array>
#include <atomic>
#include <functional>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/Crc32c.hpp>
#include <pubsub_itc_fw/SharedRingBufferReader.hpp>
#include <pubsub_itc_fw/SharedRingBufferReaderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SharedRingBufferWriter.hpp>

namespace pubsub_itc_fw::tests_common {

/// A ring buffer in ordinary memory, with both its ends in one program, and a function called at each step.
class SharedRingBufferForTest {
  public:
    /// Calls the test's functions at each step, and with each value read from the shared memory.
    class Observer {
      public:
        ~Observer() = default;

        template <typename Reached>
        Observer(Reached reached, std::function<void(uint64_t)> loaded = nothing_loaded) : reached_(std::move(reached)), loaded_(std::move(loaded)) {}

        void operator()(SharedRingBufferStep step) const {
            reached_(step);
        }

        void loaded(uint64_t value) const {
            loaded_(value);
        }

      private:
        std::function<void(SharedRingBufferStep)> reached_;
        std::function<void(uint64_t)> loaded_;
    };

    using Writer = SharedRingBufferWriter<Observer>;
    using Reader = SharedRingBufferReader<Observer>;

    ~SharedRingBufferForTest() = default;
    SharedRingBufferForTest(const SharedRingBufferForTest&) = delete;
    SharedRingBufferForTest& operator=(const SharedRingBufferForTest&) = delete;

    explicit SharedRingBufferForTest(int64_t slot_count)
        : blocks_(static_cast<size_t>(SharedRingBufferSenderPart::bytes_needed(slot_count)) / sizeof(Block))
        , slot_count_(slot_count)
        , sender_part_(SharedRingBufferSenderPart::create(blocks_.data(), slot_count)) {}

    [[nodiscard]] Writer writer(std::function<void()> wake_reader = nothing_to_wake, Observer observer = nothing_to_observe) {
        return Writer(sender_part_, reader_part_, slot_count_, std::move(wake_reader), std::move(observer));
    }

    [[nodiscard]] Reader reader(std::function<void()> wake_writer = nothing_to_wake, Observer observer = nothing_to_observe) {
        return Reader(sender_part_, reader_part_, slot_count_, longest_message(), std::move(wake_writer), std::move(observer));
    }

    [[nodiscard]] int64_t longest_message() const {
        return SharedRingBufferSenderPart::longest_message(slot_count_);
    }

    [[nodiscard]] int64_t slot_count() const {
        return slot_count_;
    }

    [[nodiscard]] SharedRingBufferSenderPart& sender_part() {
        return sender_part_;
    }

    [[nodiscard]] SharedRingBufferReaderPart& reader_part() {
        return reader_part_;
    }

    /// The mark of the slot a position is in.
    [[nodiscard]] std::atomic<int64_t>& mark(int64_t position) {
        return sender_part_.marks()[SharedRingBufferSenderPart::slot_of(position, slot_count_)];
    }

    /// A word of the message at a position: 0 is its length, 1 its check value.
    [[nodiscard]] std::atomic<uint64_t>& word(int64_t position, int64_t index) {
        return sender_part_.words(slot_count_)[SharedRingBufferSenderPart::word_of(position, index, slot_count_)];
    }

    static void nothing_to_wake() {}
    static void nothing_to_observe(SharedRingBufferStep) {}
    static void nothing_loaded(uint64_t) {}

    /// The check value of the message now in the slots at a position, if it were this long, as a hostile program would work it out.
    [[nodiscard]] uint64_t check_value_of(int64_t position, int64_t length) {
        std::vector<uint64_t> content(static_cast<size_t>(length + 7) / 8);
        for (size_t index = 0; index < content.size(); ++index) {
            content[index] = word(position, SharedRingBufferSenderPart::header_words + static_cast<int64_t>(index)).load();
        }
        return SharedRingBufferSenderPart::check_value(position, length, Crc32c::compute(content.data(), static_cast<size_t>(length)));
    }

  private:
    struct alignas(64) Block {
        std::array<uint8_t, 64> bytes;
    };

    std::vector<Block> blocks_;
    int64_t slot_count_;
    SharedRingBufferSenderPart& sender_part_;
    SharedRingBufferReaderPart reader_part_;
};

} // namespaces
