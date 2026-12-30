// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>
#include <cstring>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/tests_common/SharedRingBufferForTest.hpp>

/*
 * Runs the ring buffer as hard as it can be run: a few slots, so that it is nearly always full or empty; two writers; and
 * every thread held up at random between any two of its steps. Each test prints the number its random choices start from
 * when it fails.
 */

namespace pubsub_itc_fw::tests {

namespace {

using std::chrono::microseconds;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

using tests_common::SharedRingBufferForTest;

using SendOutcome = SharedRingBufferSendOutcome;
using TakeOutcome = SharedRingBufferTakeOutcome;

constexpr size_t writer_count = SharedRingBufferSenderPart::most_writers;

/// Longer than any thread is held up for, so a thread that sleeps for this long has been forgotten.
constexpr std::chrono::seconds forgotten_after{5};

/// Wakes a sleeping thread. As with an eventfd, a signal sent before the thread sleeps is not lost.
class Signal {
  public:
    void send() {
        {
            const std::lock_guard<std::mutex> hold(mutex_);
            sent_ = true;
        }
        condition_.notify_one();
    }

    /// Sleeps until signalled. Returns whether it was, within the time a thread must be woken in.
    [[nodiscard]] bool wait() {
        std::unique_lock<std::mutex> hold(mutex_);
        const bool woken = condition_.wait_for(hold, forgotten_after, [this] { return sent_; });
        sent_ = false;
        return woken;
    }

  private:
    std::mutex mutex_;
    std::condition_variable condition_;
    bool sent_{false};
};

/// Holds the calling thread up at random steps: mostly not at all, sometimes by giving up the processor, rarely by sleeping.
SharedRingBufferForTest::Observer held_up_at_random(uint64_t seed) {
    return [random = std::mt19937_64(seed)](SharedRingBufferStep step) mutable {
        // Not before every use of the memory: SharedRingBufferEveryOrderTest does that, and here it would leave time for far fewer messages.
        if (step == SharedRingBufferStep::AboutToUseSharedMemory) {
            return;
        }
        const uint64_t choice = random() % 512;
        if (choice == 0) {
            std::this_thread::sleep_for(microseconds(random() % 100));
        } else if (choice < 32) {
            std::this_thread::yield();
        }
    };
}

/// A message whose every word depends on its writer and its number, so that a mixture of two is noticed.
std::vector<uint8_t> make_message(size_t writer, int64_t number, int64_t length) {
    std::vector<uint8_t> message(static_cast<size_t>(length));
    for (size_t index = 0; index < message.size(); ++index) {
        message[index] = static_cast<uint8_t>((static_cast<size_t>(number) * 31U + writer * 101U + index / 8U) & 0xffU);
    }
    const std::array<int64_t, 2> identity{static_cast<int64_t>(writer), number};
    std::memcpy(message.data(), identity.data(), sizeof(identity));
    return message;
}

/// The shortest message make_message can make.
constexpr int64_t shortest_message = 16;

/// Checks that messages are whole, and that those of each writer come in order with none missing.
class ArrivalCheck {
  public:
    /// Returns what is wrong with the message, or an empty string.
    [[nodiscard]] std::string check(SimpleSpan<const uint8_t> message) {
        std::array<int64_t, 2> identity{};
        if (message.size() < sizeof(identity)) {
            return "too short to be a message that was sent";
        }
        std::memcpy(identity.data(), message.data(), sizeof(identity));
        if (identity[0] < 0 || identity[0] >= static_cast<int64_t>(writer_count)) {
            return "from no writer";
        }
        const auto writer = static_cast<size_t>(identity[0]);
        if (identity[1] != next_.at(writer)) {
            return "number " + std::to_string(identity[1]) + " of writer " + std::to_string(writer) + ", when number " + std::to_string(next_.at(writer)) +
                   " was next";
        }
        ++next_.at(writer);
        last_writer_ = writer;
        const std::vector<uint8_t> expected = make_message(writer, identity[1], static_cast<int64_t>(message.size()));
        return std::equal(expected.begin(), expected.end(), message.begin()) ? "" : "not whole";
    }

    [[nodiscard]] size_t last_writer() const {
        return last_writer_;
    }

    [[nodiscard]] int64_t last_number() const {
        return next_.at(last_writer_) - 1;
    }

    [[nodiscard]] int64_t total() const {
        return next_[0] + next_[1];
    }

  private:
    std::array<int64_t, writer_count> next_{};
    size_t last_writer_{0};
};

/**
 * For each writer, a value for each message in ordinary memory, written once the message has been copied in and read after it is
 * taken. Everything in the ring buffer is atomic, so ThreadSanitizer could not tell if its orderings were too weak. These are not,
 * so it reports a race on them unless taking a message happens after all that its sender did before completing it. They are not
 * written before the send, because publishing the reserved position would hand them over whatever the header and the mark did.
 */
using WrittenBeforeCompleting = std::array<std::vector<int64_t>, writer_count>;

/// Sends messages of random lengths, sleeping whenever the buffer is full. Returns whether it was woken every time.
bool send_all(SharedRingBufferForTest& buffer, size_t writer_number, int64_t message_count, Signal& reader_signal, Signal& own_signal,
              std::vector<int64_t>& written_before_completing, uint64_t seed) {
    int64_t number = 0;
    auto writer = buffer.writer(
        writer_number, [&] { reader_signal.send(); },
        [&, hold_up = held_up_at_random(seed)](SharedRingBufferStep step) {
            if (step == SharedRingBufferStep::WriterCopiedMessage) {
                written_before_completing.at(static_cast<size_t>(number)) = number;
            }
            hold_up(step);
        });
    std::mt19937_64 random(seed + 1);
    for (; number < message_count; ++number) {
        const int64_t length = shortest_message + static_cast<int64_t>(random() % static_cast<uint64_t>(buffer.longest_message() - shortest_message + 1));
        const std::vector<uint8_t> message = make_message(writer_number, number, length);
        while (true) {
            const SendOutcome outcome = writer.send(message);
            if (outcome == SendOutcome::Sent) {
                break;
            }
            if (outcome == SendOutcome::ReaderPositionDamaged) {
                return false;
            }
            if (writer.may_wait_for_room(length)) {
                const bool woken = own_signal.wait();
                writer.stopped_waiting_for_room();
                if (!woken) {
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespaces

class SharedRingBufferStressTest : public ::testing::TestWithParam<int64_t> {};

TEST_P(SharedRingBufferStressTest, EveryMessageOfTwoWritersArrivesWholeAndInOrderAndNoThreadIsForgotten) {
    constexpr int64_t messages_from_each = 40'000;
    const uint64_t seed = std::random_device{}();
    SCOPED_TRACE("random choices start from " + std::to_string(seed));
    SharedRingBufferForTest buffer(GetParam());
    Signal reader_signal;
    std::array<Signal, writer_count> writer_signals;
    std::array<bool, writer_count> always_woken{};
    WrittenBeforeCompleting written_before_completing;
    for (std::vector<int64_t>& values : written_before_completing) {
        values.resize(static_cast<size_t>(messages_from_each), -1);
    }
    std::vector<std::thread> writers;
    for (size_t number = 0; number < writer_count; ++number) {
        writers.emplace_back([&, number] {
            always_woken.at(number) = send_all(buffer, number, messages_from_each, reader_signal, writer_signals.at(number),
                                               written_before_completing.at(number), seed + 10 * number);
        });
    }

    auto reader = buffer.reader({[&] { writer_signals[0].send(); }, [&] { writer_signals[1].send(); }}, held_up_at_random(seed + 100));
    ArrivalCheck arrivals;
    std::string wrong;
    while (arrivals.total() < 2 * messages_from_each && wrong.empty()) {
        const TakeOutcome outcome = reader.take();
        if (outcome == TakeOutcome::Message) {
            wrong = arrivals.check(reader.message());
            if (wrong.empty() &&
                written_before_completing.at(arrivals.last_writer()).at(static_cast<size_t>(arrivals.last_number())) != arrivals.last_number()) {
                wrong = "taken before all that its sender did first could be seen";
            }
        } else if (outcome == TakeOutcome::Damaged) {
            wrong = "taken for damage: " + std::to_string(static_cast<int>(reader.damage()));
        } else if (reader.may_sleep()) {
            wrong = reader_signal.wait() ? "" : "the reader was forgotten";
            reader.stopped_sleeping();
        }
    }
    EXPECT_EQ(wrong, "") << "after " << arrivals.total() << " messages";
    // After a failure the writers may be waiting for room that will never come: let them see a damaged position, and stop.
    if (!wrong.empty()) {
        buffer.reader_part().read_position.store(-1);
        writer_signals[0].send();
        writer_signals[1].send();
    }
    for (std::thread& writer : writers) {
        writer.join();
    }
    EXPECT_TRUE(always_woken[0] && always_woken[1]);
}

INSTANTIATE_TEST_SUITE_P(FewSlots, SharedRingBufferStressTest, ::testing::Values(2, 4, 8, 64));

TEST(SharedRingBufferBothWaysStressTest, CommandsAndReportsNeverWaitForOneAnother) {
    // The rules of the sequencer and the matching engine: the thread that takes reports never waits for room to send a command. An
    // answer is up to three reports, and no command is taken while three or more reports are untaken, so eight slots always have room.
    constexpr int64_t command_count = 100'000;
    constexpr int64_t pause_at = 3;
    const uint64_t seed = std::random_device{}();
    SCOPED_TRACE("random choices start from " + std::to_string(seed));
    SharedRingBufferForTest commands(2);
    SharedRingBufferForTest reports(8);
    std::atomic<int64_t> reports_sent{0};
    std::atomic<bool> all_commands_applied{false};
    std::atomic<bool> reports_were_full{false};
    std::atomic<bool> stop{false};

    std::thread engine([&] {
        auto reader = commands.reader({SharedRingBufferForTest::nothing_to_wake, SharedRingBufferForTest::nothing_to_wake}, held_up_at_random(seed));
        auto writer = reports.writer(0, SharedRingBufferForTest::nothing_to_wake, held_up_at_random(seed + 1));
        for (int64_t applied = 0; applied < command_count && !stop.load();) {
            if (reports_sent.load() - reports.reader_part().read_position.load() >= pause_at || reader.take() != TakeOutcome::Message) {
                std::this_thread::yield();
                continue;
            }
            for (int64_t report = 0; report <= applied % 3; ++report) {
                if (writer.send(make_message(0, applied, shortest_message)) != SendOutcome::Sent) {
                    reports_were_full.store(true);
                    return;
                }
                reports_sent.fetch_add(1);
            }
            ++applied;
        }
        all_commands_applied.store(!stop.load());
    });

    auto writer = commands.writer(0, SharedRingBufferForTest::nothing_to_wake, held_up_at_random(seed + 2));
    auto reader = reports.reader({SharedRingBufferForTest::nothing_to_wake, SharedRingBufferForTest::nothing_to_wake}, held_up_at_random(seed + 3));
    int64_t commands_sent = 0;
    int64_t reports_taken = 0;
    const steady_clock::time_point deadline = steady_clock::now() + forgotten_after;
    while (!(all_commands_applied.load() && reports_taken == reports_sent.load()) && !reports_were_full.load() && steady_clock::now() < deadline) {
        if (commands_sent < command_count && writer.send(make_message(0, commands_sent, shortest_message)) == SendOutcome::Sent) {
            ++commands_sent;
        }
        if (reader.take() == TakeOutcome::Message) {
            ++reports_taken;
        }
    }
    stop.store(true);
    engine.join();
    EXPECT_TRUE(all_commands_applied.load()) << commands_sent << " commands sent, " << reports_taken << " reports taken";
    EXPECT_FALSE(reports_were_full.load());
    EXPECT_EQ(reports_taken, reports_sent.load());
}

namespace {

/// Overwrites one value the checks answer for, chosen at random, with another value chosen at random. Messages take one slot in
/// the test that uses this, so the first two words of every slot are a header.
void damage_one_value(SharedRingBufferForTest& buffer, std::mt19937_64& random) {
    const auto slot = static_cast<int64_t>(random() % static_cast<uint64_t>(buffer.slot_count()));
    const int64_t about_now = buffer.sender_part().published_reserved_position.load();
    // Near the values in use, because those are the ones that are hard to tell from right.
    const int64_t value = about_now + static_cast<int64_t>(random() % 16) - 8;
    const uint64_t choice = random() % 5;
    if (choice == 0) {
        buffer.mark(slot).store(value);
    } else if (choice == 1) {
        buffer.word(slot, 0).store(random() % 64);
    } else if (choice == 2) {
        buffer.word(slot, 1).store(random());
    } else if (choice == 3) {
        buffer.sender_part().published_reserved_position.store(value);
    } else {
        buffer.reader_part().read_position.store(value);
    }
}

} // namespaces

TEST(SharedRingBufferDamageStressTest, WithOneValueDamagedNoMessageIsLostOrMixedAndTheConnectionNeverStopsUnnoticed) {
    constexpr int rounds = 1500;
    constexpr int64_t messages_from_each = 200;
    constexpr milliseconds time_limit{20};
    const uint64_t seed = std::random_device{}();
    SCOPED_TRACE("random choices start from " + std::to_string(seed));
    std::mt19937_64 random(seed);
    int noticed = 0;
    for (int round = 0; round < rounds; ++round) {
        SharedRingBufferForTest buffer(int64_t{2} << (random() % 3));
        std::atomic<bool> closed{false};
        std::vector<std::thread> threads;
        for (size_t number = 0; number < writer_count; ++number) {
            threads.emplace_back([&, number, writer_seed = random()] {
                auto writer = buffer.writer(number, SharedRingBufferForTest::nothing_to_wake, held_up_at_random(writer_seed));
                std::mt19937_64 lengths(writer_seed);
                for (int64_t sent = 0; sent < messages_from_each && !closed.load();) {
                    const auto length = shortest_message + static_cast<int64_t>(lengths() % 33);
                    const SendOutcome outcome = writer.send(make_message(number, sent, length));
                    if (outcome == SendOutcome::Sent) {
                        ++sent;
                    } else if (outcome == SendOutcome::ReaderPositionDamaged) {
                        closed.store(true);
                    } else {
                        std::this_thread::yield();
                    }
                }
            });
        }
        threads.emplace_back([&, damage_seed = random()] {
            std::mt19937_64 choices(damage_seed);
            std::this_thread::sleep_for(microseconds(choices() % 300));
            damage_one_value(buffer, choices);
        });

        auto reader = buffer.reader({SharedRingBufferForTest::nothing_to_wake, SharedRingBufferForTest::nothing_to_wake}, held_up_at_random(random()));
        ArrivalCheck arrivals;
        std::string wrong;
        const steady_clock::time_point deadline = steady_clock::now() + forgotten_after;
        while (!closed.load() && wrong.empty() && arrivals.total() < 2 * messages_from_each) {
            const TakeOutcome outcome = reader.take();
            if (outcome == TakeOutcome::Message) {
                wrong = arrivals.check(reader.message());
            } else if (outcome == TakeOutcome::Damaged || reader.time_waiting_for_reserved_message(steady_clock::now()) > time_limit) {
                closed.store(true);
            } else if (steady_clock::now() > deadline) {
                wrong = "stopped without anyone noticing";
            }
        }
        noticed += closed.load() ? 1 : 0;
        closed.store(true);
        for (std::thread& thread : threads) {
            thread.join();
        }
        ASSERT_EQ(wrong, "") << "in round " << round << ", after " << arrivals.total() << " messages";
    }
    // If nothing were ever noticed, the damage would not be reaching the memory in time to matter.
    EXPECT_GT(noticed, rounds / 10);
    RecordProperty("rounds_in_which_damage_was_noticed", noticed);
}

} // namespaces
