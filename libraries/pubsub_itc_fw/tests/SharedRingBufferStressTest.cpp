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
#include <pubsub_itc_fw/SharedRingBufferReader.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SharedRingBufferWriter.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/tests_common/SharedRingBufferForTest.hpp>

/*
 * Runs the ring buffer as hard as it can be run: a few slots, so that it is nearly always full or empty; its writer handed from
 * one thread to another and back; and every thread held up at random between any two of its steps. Each test prints the number
 * its random choices start from when it fails.
 */

namespace pubsub_itc_fw::tests {

namespace {

using std::chrono::microseconds;
using std::chrono::milliseconds;
using std::chrono::steady_clock;

using tests_common::SharedRingBufferForTest;

using SendOutcome = SharedRingBufferSendOutcome;
using TakeOutcome = SharedRingBufferTakeOutcome;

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

/// A message whose every word depends on its number, so that a mixture of two is noticed.
std::vector<uint8_t> make_message(int64_t number, int64_t length) {
    std::vector<uint8_t> message(static_cast<size_t>(length));
    for (size_t index = 0; index < message.size(); ++index) {
        message[index] = static_cast<uint8_t>((static_cast<size_t>(number) * 31U + index / 8U) & 0xffU);
    }
    std::memcpy(message.data(), &number, sizeof(number));
    return message;
}

/// The shortest message make_message can make.
constexpr int64_t shortest_message = 8;

/// Returns what is wrong with a message that should be the one with this number, or an empty string.
std::string wrong_with(SimpleSpan<const uint8_t> message, int64_t number) {
    int64_t received = 0;
    if (message.size() < sizeof(received)) {
        return "too short to be a message that was sent";
    }
    std::memcpy(&received, message.data(), sizeof(received));
    if (received != number) {
        return "number " + std::to_string(received) + ", when number " + std::to_string(number) + " was next";
    }
    const std::vector<uint8_t> expected = make_message(number, static_cast<int64_t>(message.size()));
    return std::equal(expected.begin(), expected.end(), message.begin()) ? "" : "not whole";
}

/**
 * What two threads that take turns with one writer pass between them. Nothing in it is atomic, nor is anything in the writer, so
 * ThreadSanitizer reports a race if handing it over is not enough to make what one thread wrote seen by the other.
 */
struct HandedOver {
    int64_t next_message{0};
    bool stop{false};
};

/// Sends messages of random lengths while it is this thread's turn, sleeping whenever the buffer is full, and hands over after a
/// random number of them. Returns whether it was woken every time.
template <typename Writer>
bool send_in_turn(Writer& writer, HandedOver& handed_over, int64_t message_count, int64_t longest_message, Signal& room, Signal& own_turn, Signal& other_turn,
                  uint64_t seed) {
    std::mt19937_64 random(seed);
    while (true) {
        if (!own_turn.wait()) {
            return false;
        }
        int64_t left_in_turn = 1 + static_cast<int64_t>(random() % 20);
        while (!handed_over.stop && handed_over.next_message < message_count && left_in_turn > 0) {
            const int64_t length = shortest_message + static_cast<int64_t>(random() % static_cast<uint64_t>(longest_message - shortest_message + 1));
            const std::vector<uint8_t> message = make_message(handed_over.next_message, length);
            SendOutcome outcome = writer.send(message);
            while (outcome == SendOutcome::Full && !handed_over.stop) {
                if (writer.may_wait_for_room(length)) {
                    handed_over.stop = !room.wait();
                    writer.stopped_waiting_for_room();
                }
                outcome = writer.send(message);
            }
            handed_over.stop = handed_over.stop || outcome != SendOutcome::Sent;
            ++handed_over.next_message;
            --left_in_turn;
        }
        const bool finished = handed_over.stop || handed_over.next_message == message_count;
        const bool well = !handed_over.stop;
        other_turn.send();
        if (finished) {
            return well;
        }
    }
}

} // namespaces

class SharedRingBufferStressTest : public ::testing::TestWithParam<int64_t> {};

TEST_P(SharedRingBufferStressTest, EveryMessageArrivesWholeAndInOrderAndNoThreadIsForgottenAsTwoThreadsTakeTurnsToSend) {
    constexpr int64_t message_count = 80'000;
    const uint64_t seed = std::random_device{}();
    SCOPED_TRACE("random choices start from " + std::to_string(seed));
    SharedRingBufferForTest buffer(GetParam());
    Signal reader_signal;
    Signal room;
    std::array<Signal, 2> turns;
    std::array<bool, 2> always_woken{};
    HandedOver handed_over;
    // A value for each message in ordinary memory, written once the message has been copied in and read after it is taken. Everything
    // in the ring buffer is atomic, so ThreadSanitizer could not tell if its orderings were too weak. These are not, so it reports a
    // race on them unless taking a message happens after all that its sender did before completing it. They are not written before the
    // send, because publishing the reserved position would hand them over whatever the header and the mark did.
    std::vector<int64_t> written_before_completing(static_cast<size_t>(message_count), -1);
    auto writer = buffer.writer([&] { reader_signal.send(); }, {[&, hold_up = held_up_at_random(seed)](SharedRingBufferStep step) mutable {
                                    if (step == SharedRingBufferStep::WriterCopiedMessage) {
                                        written_before_completing.at(static_cast<size_t>(handed_over.next_message)) = handed_over.next_message;
                                    }
                                    hold_up(step);
                                }});
    std::vector<std::thread> senders;
    for (size_t index = 0; index < 2; ++index) {
        senders.emplace_back([&, index] {
            always_woken.at(index) =
                send_in_turn(writer, handed_over, message_count, buffer.longest_message(), room, turns.at(index), turns.at(1 - index), seed + 1 + index);
        });
    }
    turns[0].send();

    auto reader = buffer.reader([&] { room.send(); }, held_up_at_random(seed + 100));
    int64_t taken = 0;
    std::string wrong;
    while (taken < message_count && wrong.empty()) {
        const TakeOutcome outcome = reader.take();
        if (outcome == TakeOutcome::Message) {
            wrong = wrong_with(reader.message(), taken);
            if (wrong.empty() && written_before_completing.at(static_cast<size_t>(taken)) != taken) {
                wrong = "taken before all that its sender did first could be seen";
            }
            ++taken;
        } else if (outcome == TakeOutcome::Damaged) {
            wrong = "taken for damage: " + std::to_string(static_cast<int>(reader.damage()));
        } else if (reader.may_sleep()) {
            wrong = reader_signal.wait() ? "" : "the reader was forgotten";
            reader.stopped_sleeping();
        }
    }
    EXPECT_EQ(wrong, "") << "after " << taken << " messages";
    // After a failure the sender may be waiting for room that will never come: let it see a damaged position, and stop.
    if (!wrong.empty()) {
        buffer.reader_part().read_position.store(-1);
        room.send();
    }
    for (std::thread& sender : senders) {
        sender.join();
    }
    EXPECT_TRUE(always_woken[0] && always_woken[1]);
}

INSTANTIATE_TEST_SUITE_P(FewSlots, SharedRingBufferStressTest, ::testing::Values(2, 4, 8, 64));

namespace {

/// Waits for a signal without giving up the processor, so that the thread goes on within nanoseconds of being woken.
[[nodiscard]] bool spin_until_signalled(std::atomic<bool>& signalled) {
    const steady_clock::time_point deadline = steady_clock::now() + forgotten_after;
    while (!signalled.exchange(false)) {
        if (steady_clock::now() > deadline) {
            return false;
        }
    }
    return true;
}

/// Passes up to about a hundred nanoseconds.
void pass_a_moment(std::mt19937_64& random) {
    for (uint64_t left = random() % 64; left > 0; --left) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
}

} // namespaces

TEST(SharedRingBufferSleepStressTest, NeitherEndIsForgottenWhenBothDecideWithinNanosecondsOfOneAnother) {
    // One thread writes and then looks at the other's flag, while the other sets its flag and then looks at what was written. A
    // processor may let the look overtake the write unless told not to, and then each misses what the other did. That takes both
    // to do it within a few nanoseconds, so nothing here observes the steps, and each message fills the buffer, so that both ends
    // are about to sleep for every message.
    constexpr int64_t message_count = 5'000'000;
    const uint64_t seed = std::random_device{}();
    SCOPED_TRACE("random choices start from " + std::to_string(seed));
    SharedRingBufferForTest buffer(2);
    std::atomic<bool> reader_signalled{false};
    std::atomic<bool> writer_signalled{false};
    std::atomic<bool> stop{false};
    bool writer_forgotten = false;
    std::thread sender([&] {
        SharedRingBufferWriter<> writer(buffer.sender_part(), buffer.reader_part(), buffer.slot_count(), [&] { reader_signalled.store(true); });
        std::mt19937_64 random(seed);
        const std::vector<uint8_t> message = make_message(0, buffer.longest_message());
        for (int64_t sent = 0; sent < message_count && !stop.load() && !writer_forgotten;) {
            pass_a_moment(random);
            if (writer.send(message) == SendOutcome::Sent) {
                ++sent;
            } else if (writer.may_wait_for_room(buffer.longest_message())) {
                writer_forgotten = !spin_until_signalled(writer_signalled);
                writer.stopped_waiting_for_room();
            }
        }
    });

    SharedRingBufferReader<> reader(buffer.sender_part(), buffer.reader_part(), buffer.slot_count(), buffer.longest_message(),
                                    [&] { writer_signalled.store(true); });
    std::mt19937_64 random(seed + 1);
    int64_t taken = 0;
    bool reader_forgotten = false;
    while (taken < message_count && !reader_forgotten) {
        pass_a_moment(random);
        if (reader.take() == TakeOutcome::Message) {
            ++taken;
        } else if (reader.may_sleep()) {
            reader_forgotten = !spin_until_signalled(reader_signalled);
            reader.stopped_sleeping();
        }
    }
    stop.store(true);
    writer_signalled.store(true);
    sender.join();
    EXPECT_FALSE(reader_forgotten) << "after " << taken << " messages";
    EXPECT_FALSE(writer_forgotten);
    EXPECT_EQ(taken, message_count);
}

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
        auto reader = commands.reader(SharedRingBufferForTest::nothing_to_wake, held_up_at_random(seed));
        auto writer = reports.writer(SharedRingBufferForTest::nothing_to_wake, held_up_at_random(seed + 1));
        for (int64_t applied = 0; applied < command_count && !stop.load();) {
            if (reports_sent.load() - reports.reader_part().read_position.load() >= pause_at || reader.take() != TakeOutcome::Message) {
                std::this_thread::yield();
                continue;
            }
            for (int64_t report = 0; report <= applied % 3; ++report) {
                if (writer.send(make_message(applied, shortest_message)) != SendOutcome::Sent) {
                    reports_were_full.store(true);
                    return;
                }
                reports_sent.fetch_add(1);
            }
            ++applied;
        }
        all_commands_applied.store(!stop.load());
    });

    auto writer = commands.writer(SharedRingBufferForTest::nothing_to_wake, held_up_at_random(seed + 2));
    auto reader = reports.reader(SharedRingBufferForTest::nothing_to_wake, held_up_at_random(seed + 3));
    int64_t commands_sent = 0;
    int64_t reports_taken = 0;
    const steady_clock::time_point deadline = steady_clock::now() + forgotten_after;
    while (!(all_commands_applied.load() && reports_taken == reports_sent.load()) && !reports_were_full.load() && steady_clock::now() < deadline) {
        if (commands_sent < command_count && writer.send(make_message(commands_sent, shortest_message)) == SendOutcome::Sent) {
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

/// Overwrites one value anywhere in the memory, chosen at random, with another value chosen at random.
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
        const auto index = static_cast<int64_t>(random() % static_cast<uint64_t>(SharedRingBufferSenderPart::words_in_slot));
        buffer.word(slot, index).fetch_xor(uint64_t{1} << (random() % 64));
    } else if (choice == 3) {
        buffer.sender_part().published_reserved_position.store(value);
    } else {
        buffer.reader_part().read_position.store(value);
    }
}

} // namespaces

TEST(SharedRingBufferDamageStressTest, WithOneValueDamagedNoMessageIsLostOrMixedAndTheConnectionNeverStopsUnnoticed) {
    constexpr int rounds = 1500;
    constexpr int64_t message_count = 400;
    constexpr milliseconds time_limit{20};
    const uint64_t seed = std::random_device{}();
    SCOPED_TRACE("random choices start from " + std::to_string(seed));
    std::mt19937_64 random(seed);
    int noticed = 0;
    for (int round = 0; round < rounds; ++round) {
        SharedRingBufferForTest buffer(int64_t{2} << (random() % 3));
        std::atomic<bool> closed{false};
        std::vector<std::thread> threads;
        threads.emplace_back([&, writer_seed = random()] {
            auto writer = buffer.writer(SharedRingBufferForTest::nothing_to_wake, held_up_at_random(writer_seed));
            std::mt19937_64 lengths(writer_seed);
            for (int64_t sent = 0; sent < message_count && !closed.load();) {
                const auto length = shortest_message + static_cast<int64_t>(lengths() % static_cast<uint64_t>(buffer.longest_message() - shortest_message + 1));
                const SendOutcome outcome = writer.send(make_message(sent, length));
                if (outcome == SendOutcome::Sent) {
                    ++sent;
                } else if (outcome == SendOutcome::ReaderPositionDamaged) {
                    closed.store(true);
                } else {
                    std::this_thread::yield();
                }
            }
        });
        threads.emplace_back([&, damage_seed = random()] {
            std::mt19937_64 choices(damage_seed);
            std::this_thread::sleep_for(microseconds(choices() % 300));
            damage_one_value(buffer, choices);
        });

        auto reader = buffer.reader(SharedRingBufferForTest::nothing_to_wake, held_up_at_random(random()));
        int64_t taken = 0;
        std::string wrong;
        const steady_clock::time_point deadline = steady_clock::now() + forgotten_after;
        while (!closed.load() && wrong.empty() && taken < message_count) {
            const TakeOutcome outcome = reader.take();
            if (outcome == TakeOutcome::Message) {
                wrong = wrong_with(reader.message(), taken);
                ++taken;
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
        ASSERT_EQ(wrong, "") << "in round " << round << ", after " << taken << " messages";
    }
    // If nothing were ever noticed, the damage would not be reaching the memory in time to matter.
    EXPECT_GT(noticed, rounds / 10);
    RecordProperty("rounds_in_which_damage_was_noticed", noticed);
}

} // namespaces
