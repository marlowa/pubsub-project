// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <sys/ucontext.h>
#include <ucontext.h>

#include <cstddef>
#include <cstdint>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/SharedRingBufferOutcome.hpp>
#include <pubsub_itc_fw/SharedRingBufferSenderPart.hpp>
#include <pubsub_itc_fw/SharedRingBufferStep.hpp>
#include <pubsub_itc_fw/SimpleSpan.hpp>
#include <pubsub_itc_fw/tests_common/SharedRingBufferForTest.hpp>

/*
 * Runs the ring buffer's own code through every order in which the steps of two writers and a reader can happen, with something
 * going wrong at every point, for a few messages.
 *
 * The three are not threads but contexts on one thread, each with a stack of its own, and one runs until it is about to use
 * the shared memory. Which goes on from there is chosen by the test, which runs the whole thing again for each choice it could
 * have made. A context is taken off the processor when it could have gone on at most a given number of times in one run, because
 * the number of orders grows enormously with that number, and few faults need more than two.
 *
 * This shows nothing about a processor's reordering of memory accesses, because every step is seen by all at once. The stress
 * tests run on real threads for that.
 */

namespace pubsub_itc_fw::tests {

namespace {

using std::chrono::milliseconds;
using std::chrono::steady_clock;

using tests_common::SharedRingBufferForTest;

using SendOutcome = SharedRingBufferSendOutcome;
using TakeOutcome = SharedRingBufferTakeOutcome;

constexpr size_t writer_count = SharedRingBufferSenderPart::most_writers;
constexpr size_t reader_index = writer_count;
constexpr size_t context_count = writer_count + 1;
constexpr milliseconds time_limit{1000};
/// How many times in one run a context that could go on is stopped so that another goes on instead.
constexpr int interruptions_when_nothing_goes_wrong = 3;
constexpr int interruptions_when_the_writers_die = 2;
constexpr int interruptions_with_damage = 1;
/// Far more than any run takes that comes to an end.
constexpr int most_pauses = 3000;

/// What goes wrong in a run, at a point the test chooses.
struct Mishap {
    std::string name;
    /// Changes the memory. Empty when a thread stops, or the writers' program dies, instead.
    std::function<void(SharedRingBufferForTest&)> damage;
    /// The context that stops for ever while its program goes on, or context_count for none.
    size_t stops{context_count};
};

/// What the threads were doing when a mishap struck. docs/framework/shared_memory_failures.toml has an answer for each.
struct Situations {
    std::atomic<bool> all_awake{false};
    std::atomic<bool> reader_asleep{false};
    std::atomic<bool> writer_waiting{false};
    std::atomic<bool> message_unfinished{false};
};

/// What is sent through what.
struct Shape {
    int64_t slot_count;
    /// For each writer, the length of each of its messages.
    std::array<std::vector<int64_t>, writer_count> lengths;
};

/// The orders already tried, and the next to try: at each choice, which of the possible ways to go on was taken, and how many there were.
class Choices {
  public:
    [[nodiscard]] size_t choose(size_t possible) {
        if (depth_ == taken_.size()) {
            taken_.push_back({0, possible});
        }
        return taken_.at(depth_++).first;
    }

    /// Whether the run is still making the choices of the one before it, up to the first that is different.
    [[nodiscard]] bool repeating() const {
        return depth_ < taken_.size();
    }

    /// Moves on to the next order. Returns whether there is one.
    [[nodiscard]] bool next() {
        depth_ = 0;
        while (!taken_.empty() && taken_.back().first + 1 == taken_.back().second) {
            taken_.pop_back();
        }
        if (taken_.empty()) {
            return false;
        }
        ++taken_.back().first;
        return true;
    }

    [[nodiscard]] std::string described() const {
        std::string text;
        for (const std::pair<size_t, size_t>& choice : taken_) {
            text += std::to_string(choice.first) + "/" + std::to_string(choice.second) + " ";
        }
        return text;
    }

  private:
    std::vector<std::pair<size_t, size_t>> taken_;
    size_t depth_{0};
};

/// Thrown in a context to take it down when a run ends before the context does, so that what is on its stack is destroyed.
struct Abandoned {};

/// Mixes one more value into a number that stands for all the values so far.
void mix(uint64_t& so_far, uint64_t value) {
    so_far = (so_far ^ value) * 0x9e3779b97f4a7c15ULL;
    so_far ^= so_far >> 32;
}

/**
 * The states that have been gone on from. Two orders that lead to the same memory, with each context having read the same
 * values, cannot differ from there on, so the second need not be carried further. A state is known by a number of 64 bits. Two
 * different states could have the same number, which for ten million states has odds of about one in 370,000.
 */
using StatesSeen = std::unordered_set<uint64_t>;

/// One run, in one order.
class Run {
  public:
    ~Run() = default;
    Run(const Run&) = delete;
    Run& operator=(const Run&) = delete;

    Run(const Shape& shape, const Mishap* mishap, int most_interruptions, Choices& choices, StatesSeen& states_seen, Situations& situations,
        std::vector<std::vector<uint8_t>>& stacks)
        : shape_(shape)
        , mishap_(mishap)
        , interruptions_left_(most_interruptions)
        , choices_(choices)
        , states_seen_(states_seen)
        , situations_(situations)
        , stacks_(stacks)
        , buffer_(shape.slot_count) {}

    /// Returns what went wrong that must not, or an empty string.
    [[nodiscard]] std::string carry_out() {
        for (size_t index = 0; index < context_count; ++index) {
            prepare(index);
        }
        while (wrong_.empty() && !finished()) {
            if (!choices_.repeating() && !states_seen_.insert(state()).second) {
                break;
            }
            if (++pauses_ > most_pauses) {
                wrong_ = "went on for ever";
                break;
            }
            consider_mishap();
            const std::vector<size_t> ready = ready_contexts();
            if (ready.empty()) {
                nobody_can_go_on();
                continue;
            }
            running_ = chosen_from(ready);
            resume(running_);
        }
        const bool ended = finished();
        take_down_contexts();
        return wrong_.empty() && ended ? what_is_wrong_at_the_end() : wrong_;
    }

    [[nodiscard]] bool closed() const {
        return closed_;
    }

  private:
    enum class State : int8_t { Ready, Asleep, Done };

    struct Context {
        ucontext_t registers{};
        State state{State::Ready};
        bool signalled{false};
        bool started{false};
        bool returned{false};
        /// Stands for every value the context has been given, and so for everything it holds.
        uint64_t given{1};
    };

    static void enter(uint32_t high, uint32_t low, uint32_t index) {
        Run& run = *reinterpret_cast<Run*>(static_cast<uintptr_t>(static_cast<uint64_t>(high) << 32 | low));
        try {
            if (index == reader_index) {
                run.read_all();
            } else {
                run.write_all(index);
            }
        } catch (const Abandoned&) {
            // Nothing more is wanted of it.
        }
        run.contexts_.at(index).returned = true;
        run.contexts_.at(index).state = State::Done;
    }

    /// Makes a context ready to run from its beginning, on its own stack.
    void prepare(size_t index) {
        ucontext_t& registers = contexts_.at(index).registers;
        // makecontext passes on only ints, so the address goes in two halves.
        const auto address = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(this));
        getcontext(&registers);
        registers.uc_stack.ss_sp = stacks_.at(index).data();
        registers.uc_stack.ss_size = stacks_.at(index).size();
        registers.uc_link = &scheduler_;
        makecontext(&registers, reinterpret_cast<void (*)()>(&Run::enter), 3, static_cast<uint32_t>(address >> 32), static_cast<uint32_t>(address),
                    static_cast<uint32_t>(index));
    }

    void resume(size_t index) {
        contexts_.at(index).started = true;
        swapcontext(&scheduler_, &contexts_.at(index).registers);
    }

    /// Lets every context that has not returned do so, destroying what is on its stack.
    void take_down_contexts() {
        abandoned_ = true;
        for (size_t index = 0; index < context_count; ++index) {
            if (contexts_.at(index).started && !contexts_.at(index).returned) {
                running_ = index;
                resume(index);
            }
        }
    }

    /// Back to the scheduler, which decides who goes on.
    void pause() {
        swapcontext(&contexts_.at(running_).registers, &scheduler_);
        if (abandoned_) {
            throw Abandoned();
        }
    }

    void sleep() {
        Context& context = contexts_.at(running_);
        if (!context.signalled) {
            context.state = State::Asleep;
            pause();
        }
        context.signalled = false;
        give(closed_ ? 3 : 2);
    }

    void give(uint64_t value) {
        mix(contexts_.at(running_).given, value);
    }

    void signal(size_t index) {
        Context& context = contexts_.at(index);
        context.signalled = true;
        if (context.state == State::Asleep) {
            context.state = State::Ready;
        }
    }

    static uint8_t byte_of(size_t writer, size_t number, size_t index) {
        return static_cast<uint8_t>(1 + writer * 100 + number * 10 + index / 8 % 10);
    }

    static std::vector<uint8_t> message_of(size_t writer, size_t number, int64_t length) {
        std::vector<uint8_t> message(static_cast<size_t>(length));
        for (size_t index = 0; index < message.size(); ++index) {
            message[index] = byte_of(writer, number, index);
        }
        return message;
    }

    void write_all(size_t number) {
        auto writer = buffer_.writer(number, [this] { signal(reader_index); },
                                     {[this, number](SharedRingBufferStep step) { writer_reached(number, step); }, [this](uint64_t value) { give(value); }});
        const std::vector<int64_t>& lengths = shape_.lengths.at(number);
        for (size_t sent = 0; sent < lengths.size() && !closed_;) {
            give(6);
            const SendOutcome outcome = writer.send(message_of(number, sent, lengths.at(sent)));
            if (outcome == SendOutcome::Sent) {
                ++sent;
            } else if (outcome == SendOutcome::ReaderPositionDamaged) {
                close();
            } else if (writer.may_wait_for_room(lengths.at(sent))) {
                sleep();
                writer.stopped_waiting_for_room();
            }
        }
    }

    void writer_reached(size_t number, SharedRingBufferStep step) {
        if (step == SharedRingBufferStep::WriterReservedSlots) {
            order_reserved_.push_back(number);
            complete_.push_back(false);
            place_of_.at(number) = complete_.size() - 1;
        } else if (step == SharedRingBufferStep::WriterSetMark) {
            complete_.at(place_of_.at(number)) = true;
        } else if (step == SharedRingBufferStep::AboutToUseSharedMemory) {
            pause();
        }
    }

    void read_all() {
        auto reader = buffer_.reader({[this] { signal(0); }, [this] { signal(1); }}, {[this](SharedRingBufferStep step) {
                                                                                          if (step == SharedRingBufferStep::AboutToUseSharedMemory) {
                                                                                              pause();
                                                                                          }
                                                                                      },
                                                                                      [this](uint64_t value) { give(value); }});
        while (taken_ < shape_.lengths[0].size() + shape_.lengths[1].size()) {
            const bool told_of_close = closed_;
            give(told_of_close ? 5 : 4);
            give(static_cast<uint64_t>(now_.time_since_epoch().count()));
            const TakeOutcome outcome = reader.take();
            if (outcome == TakeOutcome::Message) {
                check(reader.message());
                if (!wrong_.empty()) {
                    return;
                }
            } else if (outcome == TakeOutcome::Damaged || reader.time_waiting_for_reserved_message(now_) > time_limit) {
                close();
                return;
            } else if (told_of_close) {
                return;
            } else if (reader.may_sleep()) {
                sleep();
                reader.stopped_sleeping();
            }
        }
    }

    void check(SimpleSpan<const uint8_t> message) {
        if (taken_ >= order_reserved_.size()) {
            wrong_ = "a message was taken that nobody had sent";
            return;
        }
        const size_t writer = order_reserved_.at(taken_);
        const size_t number = next_.at(writer)++;
        const std::vector<uint8_t> expected = message_of(writer, number, shape_.lengths.at(writer).at(number));
        if (message.size() != expected.size() || !std::equal(expected.begin(), expected.end(), message.begin())) {
            wrong_ = "message " + std::to_string(taken_) + " was not the one due, whole";
        }
        ++taken_;
    }

    void close() {
        closed_ = true;
        for (size_t index = 0; index < context_count; ++index) {
            signal(index);
        }
    }

    void note_situation() {
        const bool reader_asleep = contexts_.at(reader_index).state == State::Asleep;
        const bool writer_waiting = contexts_.at(0).state == State::Asleep || contexts_.at(1).state == State::Asleep;
        const bool message_unfinished = std::find(complete_.begin(), complete_.end(), false) != complete_.end();
        if (reader_asleep) {
            situations_.reader_asleep = true;
        }
        if (writer_waiting) {
            situations_.writer_waiting = true;
        }
        if (message_unfinished) {
            situations_.message_unfinished = true;
        }
        if (!reader_asleep && !writer_waiting && !message_unfinished) {
            situations_.all_awake = true;
        }
    }

    void consider_mishap() {
        if (mishap_ == nullptr || mishap_done_ || choices_.choose(2) == 0) {
            return;
        }
        mishap_done_ = true;
        note_situation();
        if (mishap_->damage) {
            mishap_->damage(buffer_);
            return;
        }
        if (mishap_->stops != context_count) {
            contexts_.at(mishap_->stops).state = State::Done;
            return;
        }
        for (size_t writer = 0; writer < writer_count; ++writer) {
            contexts_.at(writer).state = State::Done;
        }
        must_be_taken_ = static_cast<size_t>(std::find(complete_.begin(), complete_.end(), false) - complete_.begin());
        close();
    }

    /// Stands for everything that decides what can happen from here on.
    [[nodiscard]] uint64_t state() {
        uint64_t all = 1;
        const auto add = [&all](auto value) { mix(all, static_cast<uint64_t>(value)); };
        for (int64_t slot = 0; slot < shape_.slot_count; ++slot) {
            add(buffer_.mark(slot).load());
            for (int64_t index = 0; index < SharedRingBufferSenderPart::words_in_slot; ++index) {
                add(buffer_.word(slot, index).load());
            }
        }
        add(buffer_.reserved_position());
        add(buffer_.sender_part().published_reserved_position.load());
        add(buffer_.reader_part().read_position.load());
        add(buffer_.reader_part().reader_sleeps.load());
        for (const std::atomic<bool>& waits : buffer_.sender_part().writer_waits_for_room) {
            add(waits.load());
        }
        for (const Context& context : contexts_) {
            add(context.given);
            add(context.state);
            add(context.signalled);
        }
        for (size_t place = 0; place < order_reserved_.size(); ++place) {
            add(order_reserved_.at(place));
            add(complete_.at(place));
        }
        add(running_);
        add(interruptions_left_);
        add(closed_);
        add(mishap_done_);
        add(must_be_taken_);
        add(times_all_asleep_);
        return all;
    }

    [[nodiscard]] std::vector<size_t> ready_contexts() const {
        std::vector<size_t> ready;
        for (size_t index = 0; index < context_count; ++index) {
            if (contexts_.at(index).state == State::Ready) {
                ready.push_back(index);
            }
        }
        return ready;
    }

    [[nodiscard]] size_t chosen_from(const std::vector<size_t>& ready) {
        const bool could_go_on = std::find(ready.begin(), ready.end(), running_) != ready.end();
        if (could_go_on && interruptions_left_ == 0) {
            return running_;
        }
        const size_t chosen = ready.at(choices_.choose(ready.size()));
        if (could_go_on && chosen != running_) {
            --interruptions_left_;
        }
        return chosen;
    }

    /// Everybody is asleep. That is a fault unless the memory was damaged, and then what has to save the connection is that every
    /// thread wakes by itself, and that a reserved message is not waited for beyond the time limit.
    void nobody_can_go_on() {
        if (!mishap_done_) {
            wrong_ = "every thread was asleep, and nobody was left to wake it";
            return;
        }
        if (nothing_is_left_to_do()) {
            close();
            return;
        }
        if (++times_all_asleep_ > 6) {
            wrong_ = "stopped without anyone noticing";
            return;
        }
        now_ += time_limit;
        for (size_t index = 0; index < context_count; ++index) {
            signal(index);
        }
    }

    /// When a thread has stopped for ever: whether the others have done all they can without it, so that it is right for them to
    /// wait. A message it had begun has to be dealt with if it holds up another. If it had reserved slots and stopped before
    /// saying so, and nobody has sent anything since, that is the same as if it had stopped before it began.
    [[nodiscard]] bool nothing_is_left_to_do() {
        if (mishap_->stops == context_count) {
            return false;
        }
        if (mishap_->stops == reader_index) {
            return true;
        }
        return contexts_.at(1 - mishap_->stops).state == State::Done &&
               buffer_.sender_part().published_reserved_position.load() == buffer_.reader_part().read_position.load();
    }

    [[nodiscard]] bool finished() const {
        return std::all_of(contexts_.begin(), contexts_.end(), [](const Context& context) { return context.state == State::Done; });
    }

    [[nodiscard]] std::string what_is_wrong_at_the_end() const {
        if (taken_ < must_be_taken_) {
            return "a message complete before the writers died was not taken";
        }
        const bool reader_stopped = mishap_done_ && mishap_->stops == reader_index;
        if (!closed_ && !reader_stopped && taken_ < shape_.lengths[0].size() + shape_.lengths[1].size()) {
            return "ended with messages missing";
        }
        if (closed_ && !mishap_done_) {
            return "closed when nothing was wrong";
        }
        return "";
    }

    const Shape& shape_;
    const Mishap* mishap_;
    int interruptions_left_;
    Choices& choices_;
    StatesSeen& states_seen_;
    Situations& situations_;
    std::vector<std::vector<uint8_t>>& stacks_;
    SharedRingBufferForTest buffer_;
    ucontext_t scheduler_{};
    std::array<Context, context_count> contexts_{};
    size_t running_{context_count};
    std::string wrong_;
    bool closed_{false};
    bool mishap_done_{false};
    int times_all_asleep_{0};
    int pauses_{0};
    bool abandoned_{false};
    steady_clock::time_point now_;
    std::vector<size_t> order_reserved_;
    std::vector<bool> complete_;
    std::array<size_t, writer_count> place_of_{};
    std::array<size_t, writer_count> next_{};
    size_t taken_{0};
    size_t must_be_taken_{0};
};

/// Tries every order. Returns how many there were, and adds to closed how many ended with the connection closed.
int64_t try_every_order(const Shape& shape, const Mishap* mishap, int most_interruptions, int64_t& closed, Situations& situations) {
    constexpr size_t stack_bytes = 256 * 1024;
    std::vector<std::vector<uint8_t>> stacks(context_count, std::vector<uint8_t>(stack_bytes));
    Choices choices;
    StatesSeen states_seen;
    int64_t orders = 0;
    while (true) {
        Run run(shape, mishap, most_interruptions, choices, states_seen, situations, stacks);
        const std::string wrong = run.carry_out();
        ++orders;
        closed += run.closed() ? 1 : 0;
        if (!wrong.empty()) {
            ADD_FAILURE() << wrong << (mishap != nullptr ? ", with " + mishap->name : "") << ", in order " << orders << ": " << choices.described();
            return orders;
        }
        if (!choices.next()) {
            return orders;
        }
    }
}

/// Messages of one slot, and of two and three, so that they wrap round, are too long to fit together, and fill the buffer. They are
/// no longer than that needs, because every word of a message is one more place where another context can go on.
const std::vector<Shape>& shapes() {
    static const std::vector<Shape> all{
        {2, {{{8, 8}, {8}}}},
        {2, {{{56, 8}, {8}}}},
        {4, {{{113, 8}, {8}}}},
        {4, {{{56, 8}, {56}}}},
    };
    return all;
}

/// Every single value in the memory that the ring buffer's own code reads, set to each value that could be mistaken for right.
std::vector<Mishap> every_damage(int64_t slot_count) {
    std::vector<Mishap> all;
    const auto add = [&all](std::string name, std::function<void(SharedRingBufferForTest&)> damage) {
        all.push_back({std::move(name), std::move(damage), context_count});
    };
    constexpr int64_t most_positions = 10;
    for (int64_t value = 0; value <= most_positions; ++value) {
        const std::string to = " set to " + std::to_string(value);
        for (int64_t slot = 0; slot < slot_count; ++slot) {
            add("mark " + std::to_string(slot) + to, [slot, value](SharedRingBufferForTest& buffer) { buffer.mark(slot).store(value); });
        }
        add("the published reserved position" + to,
            [value](SharedRingBufferForTest& buffer) { buffer.sender_part().published_reserved_position.store(value); });
        add("the reader's position" + to, [value](SharedRingBufferForTest& buffer) { buffer.reader_part().read_position.store(value); });
    }
    for (const bool value : {false, true}) {
        const std::string to = value ? " set" : " cleared";
        add("the reader's flag" + to, [value](SharedRingBufferForTest& buffer) { buffer.reader_part().reader_sleeps.store(value); });
        for (size_t writer = 0; writer < writer_count; ++writer) {
            add("the flag of writer " + std::to_string(writer) + to,
                [writer, value](SharedRingBufferForTest& buffer) { buffer.sender_part().writer_waits_for_room.at(writer).store(value); });
        }
    }
    return all;
}

/// A header's length and check value, for the message starting in a given slot. Only for a slot where a message starts, because
/// damage to the content of a message is not detected, by design.
std::vector<Mishap> every_header_damage(int64_t slot_count) {
    std::vector<Mishap> all;
    for (int64_t slot = 0; slot < slot_count; ++slot) {
        for (const uint64_t length : {uint64_t{0}, uint64_t{1}, uint64_t{48}, uint64_t{49}, uint64_t{112}, UINT64_MAX}) {
            all.push_back({"length " + std::to_string(length) + " in slot " + std::to_string(slot),
                           [slot, length](SharedRingBufferForTest& buffer) { buffer.word(slot, 0).store(length); }});
        }
        for (int64_t position = 0; position <= 4; ++position) {
            all.push_back({"the check value of another position in slot " + std::to_string(slot), [slot, position](SharedRingBufferForTest& buffer) {
                               buffer.word(slot, 1).store(SharedRingBufferSenderPart::check_value(position, 8));
                           }});
        }
    }
    return all;
}

/// Tries every order with each mishap, several at once. Returns how many orders there were.
int64_t try_every_mishap(const Shape& shape, const std::vector<Mishap>& mishaps, int most_interruptions, int64_t& closed) {
    std::atomic<size_t> next{0};
    std::atomic<int64_t> orders{0};
    std::atomic<int64_t> closed_in_all{0};
    std::vector<std::thread> threads;
    const size_t thread_count = std::max(1U, std::thread::hardware_concurrency() / 2);
    for (size_t index = 0; index < thread_count; ++index) {
        threads.emplace_back([&] {
            int64_t closed_here = 0;
            for (size_t mishap = next++; mishap < mishaps.size() && !::testing::Test::HasFailure(); mishap = next++) {
                Situations situations;
                orders += try_every_order(shape, &mishaps.at(mishap), most_interruptions, closed_here, situations);
                if (!situations.all_awake || !situations.reader_asleep || !situations.writer_waiting || !situations.message_unfinished) {
                    ADD_FAILURE() << mishaps.at(mishap).name << " never struck in one of the situations it must be tried in";
                }
            }
            closed_in_all += closed_here;
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    closed += closed_in_all;
    return orders;
}

void try_every_damage(const Shape& shape, int most_interruptions) {
    int64_t closed = 0;
    const int64_t orders = try_every_mishap(shape, every_damage(shape.slot_count), most_interruptions, closed);
    EXPECT_GT(closed, 0);
    ::testing::Test::RecordProperty("orders", std::to_string(orders));
}

} // namespaces

class SharedRingBufferEveryOrderTest : public ::testing::TestWithParam<size_t> {};

TEST_P(SharedRingBufferEveryOrderTest, NothingIsLostMixedOrForgottenInAnyOrder) {
    Situations situations;
    int64_t closed = 0;
    RecordProperty("orders", std::to_string(try_every_order(shapes().at(GetParam()), nullptr, interruptions_when_nothing_goes_wrong, closed, situations)));
    EXPECT_EQ(closed, 0);
}

TEST_P(SharedRingBufferEveryOrderTest, WhateverWasCompleteWhenTheWritersDiedAtAnyPointIsTaken) {
    int64_t closed = 0;
    const int64_t orders =
        try_every_mishap(shapes().at(GetParam()), {{"the writers' program dead", nullptr, context_count}}, interruptions_when_the_writers_die, closed);
    EXPECT_GT(closed, 0);
    RecordProperty("orders", std::to_string(orders));
}

TEST_P(SharedRingBufferEveryOrderTest, AThreadThatStopsForEverAtAnyPointHoldsUpNothingUnnoticed) {
    std::vector<Mishap> mishaps;
    for (size_t index = 0; index < context_count; ++index) {
        mishaps.push_back({"context " + std::to_string(index) + " stopped for ever", nullptr, index});
    }
    int64_t closed = 0;
    const int64_t orders = try_every_mishap(shapes().at(GetParam()), mishaps, interruptions_when_the_writers_die, closed);
    EXPECT_GT(closed, 0);
    RecordProperty("orders", std::to_string(orders));
}

TEST_P(SharedRingBufferEveryOrderTest, NoSingleDamageAtAnyPointLosesOrMixesAMessageOrStopsTheConnectionUnnoticed) {
    try_every_damage(shapes().at(GetParam()), interruptions_with_damage);
}

/// The same, going deeper. It takes many minutes, so it is run on purpose, with --gtest_also_run_disabled_tests.
TEST_P(SharedRingBufferEveryOrderTest, DISABLED_NoSingleDamageAtAnyPointEvenWithOneMoreInterruption) {
    try_every_damage(shapes().at(GetParam()), interruptions_with_damage + 1);
}

INSTANTIATE_TEST_SUITE_P(EveryShape, SharedRingBufferEveryOrderTest, ::testing::Range(size_t{0}, shapes().size()));

TEST(SharedRingBufferEveryOrderHeaderTest, NoDamageToAHeaderAtAnyPointLosesOrMixesAMessage) {
    // Messages of one slot only, so that the first two words of every slot are a header.
    const std::array<Shape, 2> one_slot_messages{Shape{2, {{{8, 8}, {8}}}}, Shape{4, {{{8, 8, 8}, {8, 8}}}}};
    int64_t closed = 0;
    int64_t orders = 0;
    for (const Shape& shape : one_slot_messages) {
        orders += try_every_mishap(shape, every_header_damage(shape.slot_count), interruptions_with_damage, closed);
    }
    EXPECT_GT(closed, 0);
    RecordProperty("orders", std::to_string(orders));
}

} // namespaces
