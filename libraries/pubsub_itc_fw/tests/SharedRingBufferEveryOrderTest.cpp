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
 * Runs the ring buffer's own code through every order in which the steps of the writer and the reader can happen, with something
 * going wrong at every point, for a few messages.
 *
 * The two are not threads but contexts on one thread, each with a stack of its own, and one runs until it is about to use the
 * shared memory. Which goes on from there is chosen by the test, which runs the whole thing again for each choice it could have
 * made. There is no limit on how often one interrupts the other.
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

constexpr size_t writer_index = 0;
constexpr size_t reader_index = 1;
constexpr size_t context_count = 2;
constexpr milliseconds time_limit{1000};
/// Far more than any run takes that comes to an end.
constexpr int most_pauses = 3000;

/// What goes wrong in a run, at a point the test chooses.
struct Mishap {
    std::string name;
    /// Changes to the memory, made in this order, each at a point of its own. Empty when a thread stops, or the writer's program
    /// dies, instead.
    std::vector<std::function<void(SharedRingBufferForTest&)>> damage;
    /// The context that stops for ever while its program goes on, or context_count for none.
    size_t stops{context_count};
    /// Whether the connection may stop with nobody noticing. Only what is taken is then checked.
    bool may_stop_unnoticed{false};

    /// How many things go wrong.
    [[nodiscard]] size_t strikes() const {
        return std::max(damage.size(), size_t{1});
    }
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
    /// The length of each message.
    std::vector<int64_t> lengths;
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

    Run(const Shape& shape, const Mishap* mishap, Choices& choices, StatesSeen& states_seen, Situations& situations, std::vector<std::vector<uint8_t>>& stacks)
        : shape_(shape), mishap_(mishap), choices_(choices), states_seen_(states_seen), situations_(situations), stacks_(stacks), buffer_(shape.slot_count) {}

    /// Returns what went wrong that must not, or an empty string.
    [[nodiscard]] std::string carry_out() {
        for (size_t index = 0; index < context_count; ++index) {
            prepare(index);
        }
        for (size_t next = decide_who_goes_on(); next != context_count; next = ended_ ? context_count : decide_who_goes_on()) {
            running_ = next;
            resume(next);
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
                run.write_all();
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

    /// Decides which context goes on, or that the run is at its end, for which it returns context_count.
    [[nodiscard]] size_t decide_who_goes_on() {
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
            if (!ready.empty()) {
                return ready.at(choices_.choose(ready.size()));
            }
            nobody_can_go_on();
        }
        ended_ = true;
        return context_count;
    }

    /// Where a context stops for another to go on, unless it is chosen to go on itself.
    void pause() {
        const size_t stopping = running_;
        const size_t next = decide_who_goes_on();
        if (next != stopping) {
            running_ = next;
            if (next != context_count) {
                contexts_.at(next).started = true;
            }
            swapcontext(&contexts_.at(stopping).registers, next == context_count ? &scheduler_ : &contexts_.at(next).registers);
        }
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

    /// At the top of a thread's loop, all that decides what it does from there on is these values. What else it has read is
    /// forgotten, so that runs that have come to the same place in different ways are known to be the same.
    void forget_all_but(const std::vector<uint64_t>& values) {
        contexts_.at(running_).given = 1;
        for (const uint64_t value : values) {
            give(value);
        }
    }

    /// Everything a thread reads from the shared memory comes here.
    void loaded(uint64_t value) {
        if (first_value_wanted_.at(running_)) {
            first_value_wanted_.at(running_) = false;
            first_value_.at(running_) = value;
        }
        give(value);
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

    static std::vector<uint8_t> message_of(size_t number, int64_t length) {
        std::vector<uint8_t> message(static_cast<size_t>(length));
        for (size_t index = 0; index < message.size(); ++index) {
            message[index] = static_cast<uint8_t>(1 + number * 20 + index / 8 % 20);
        }
        return message;
    }

    void write_all() {
        auto writer = buffer_.writer([this] { signal(reader_index); },
                                     {[this](SharedRingBufferStep step) { writer_reached(step); }, [this](uint64_t value) { loaded(value); }});
        const std::vector<int64_t>& lengths = shape_.lengths;
        // The first thing send reads is how far the reader has got, and it keeps that until the next send.
        uint64_t last_read_position = 0;
        for (size_t sent = 0; sent < lengths.size() && !closed_;) {
            forget_all_but({sent, last_read_position});
            first_value_wanted_.at(running_) = true;
            const SendOutcome outcome = writer.send(message_of(sent, lengths.at(sent)));
            last_read_position = first_value_.at(running_);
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

    void writer_reached(SharedRingBufferStep step) {
        if (step == SharedRingBufferStep::WriterReservedSlots) {
            ++reserved_;
        } else if (step == SharedRingBufferStep::WriterSetMark) {
            ++complete_;
        } else if (step == SharedRingBufferStep::AboutToUseSharedMemory) {
            pause();
        }
    }

    void read_all() {
        const auto reached = [this](SharedRingBufferStep step) {
            if (step == SharedRingBufferStep::AboutToUseSharedMemory) {
                pause();
            }
        };
        auto reader = buffer_.reader([this] { signal(writer_index); }, {reached, [this](uint64_t value) { loaded(value); }});
        // The reader's own idea of which message it waits for, and since when, worked out again here because it keeps it to itself.
        int64_t waiting_for_position = -1;
        std::chrono::nanoseconds waiting_since{0};
        const auto waited_too_long = [&] {
            first_value_wanted_.at(running_) = true;
            const std::chrono::nanoseconds waited = reader.time_waiting_for_reserved_message(now_);
            const bool waiting = static_cast<int64_t>(first_value_.at(running_)) != reader.position();
            waiting_for_position = waiting ? reader.position() : -1;
            waiting_since = now_.time_since_epoch() - waited;
            return waited > time_limit;
        };
        while (taken_ < shape_.lengths.size()) {
            const bool told_of_close = closed_;
            const bool waiting_for_this = waiting_for_position == reader.position();
            forget_all_but({taken_, static_cast<uint64_t>(reader.position()), waiting_for_this ? 1U + static_cast<uint64_t>(waiting_since.count()) : 0U});
            give(told_of_close ? 5 : 4);
            give(static_cast<uint64_t>(now_.time_since_epoch().count()));
            const TakeOutcome outcome = reader.take();
            if (outcome == TakeOutcome::Message) {
                check(reader.message());
                if (!wrong_.empty()) {
                    return;
                }
            } else if (outcome == TakeOutcome::Damaged || waited_too_long()) {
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
        if (taken_ >= reserved_) {
            wrong_ = "a message was taken that nobody had sent";
            return;
        }
        const std::vector<uint8_t> expected = message_of(taken_, shape_.lengths.at(taken_));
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
        const bool writer_waiting = contexts_.at(writer_index).state == State::Asleep;
        const bool message_unfinished = reserved_ > complete_;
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
        while (mishap_ != nullptr && struck_ < mishap_->strikes() && choices_.choose(2) == 1) {
            if (struck_ == 0) {
                note_situation();
            }
            ++struck_;
            if (!mishap_->damage.empty()) {
                mishap_->damage.at(struck_ - 1)(buffer_);
            } else if (mishap_->stops != context_count) {
                contexts_.at(mishap_->stops).state = State::Done;
            } else {
                contexts_.at(writer_index).state = State::Done;
                must_be_taken_ = complete_;
                close();
            }
        }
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
        add(buffer_.sender_part().published_reserved_position.load());
        add(buffer_.reader_part().read_position.load());
        add(buffer_.reader_part().reader_sleeps.load());
        add(buffer_.sender_part().writer_waits_for_room.load());
        for (const Context& context : contexts_) {
            add(context.given);
            add(context.state);
            add(context.signalled);
        }
        add(reserved_);
        add(complete_);
        add(closed_);
        add(struck_);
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

    /// Everybody is asleep. That is a fault unless the memory was damaged, and then what has to save the connection is that every
    /// thread wakes by itself, and that a reserved message is not waited for beyond the time limit.
    void nobody_can_go_on() {
        if (struck_ == 0) {
            wrong_ = "every thread was asleep, and nobody was left to wake it";
            return;
        }
        if (nothing_is_left_to_do()) {
            close();
            return;
        }
        if (++times_all_asleep_ > 6) {
            if (!mishap_->may_stop_unnoticed) {
                wrong_ = "stopped without anyone noticing";
            }
            close();
            return;
        }
        now_ += time_limit;
        for (size_t index = 0; index < context_count; ++index) {
            signal(index);
        }
    }

    /// When a thread has stopped for ever: whether the other has done all it can without it, so that it is right for it to wait. A
    /// message that had been begun has to be dealt with. If the writer had stopped before publishing that it had reserved slots,
    /// that is the same as if it had stopped before it began.
    [[nodiscard]] bool nothing_is_left_to_do() {
        if (mishap_->stops == context_count) {
            return false;
        }
        return mishap_->stops == reader_index || buffer_.sender_part().published_reserved_position.load() == buffer_.reader_part().read_position.load();
    }

    [[nodiscard]] bool finished() const {
        return std::all_of(contexts_.begin(), contexts_.end(), [](const Context& context) { return context.state == State::Done; });
    }

    [[nodiscard]] std::string what_is_wrong_at_the_end() const {
        if (taken_ < must_be_taken_) {
            return "a message complete before the writer died was not taken";
        }
        const bool reader_stopped = struck_ > 0 && mishap_->stops == reader_index;
        if (!closed_ && !reader_stopped && taken_ < shape_.lengths.size()) {
            return "ended with messages missing";
        }
        if (closed_ && struck_ == 0) {
            return "closed when nothing was wrong";
        }
        return "";
    }

    const Shape& shape_;
    const Mishap* mishap_;
    Choices& choices_;
    StatesSeen& states_seen_;
    Situations& situations_;
    std::vector<std::vector<uint8_t>>& stacks_;
    SharedRingBufferForTest buffer_;
    ucontext_t scheduler_{};
    std::array<Context, context_count> contexts_{};
    size_t running_{context_count};
    std::array<bool, context_count> first_value_wanted_{};
    std::array<uint64_t, context_count> first_value_{};
    std::string wrong_;
    bool closed_{false};
    size_t struck_{0};
    int times_all_asleep_{0};
    int pauses_{0};
    bool ended_{false};
    bool abandoned_{false};
    steady_clock::time_point now_;
    size_t reserved_{0};
    size_t complete_{0};
    size_t taken_{0};
    size_t must_be_taken_{0};
};

/// Tries every order. Returns how many there were, and adds to closed how many ended with the connection closed.
int64_t try_every_order(const Shape& shape, const Mishap* mishap, int64_t& closed, Situations& situations) {
    constexpr size_t stack_bytes = 256 * 1024;
    std::vector<std::vector<uint8_t>> stacks(context_count, std::vector<uint8_t>(stack_bytes));
    Choices choices;
    StatesSeen states_seen;
    int64_t orders = 0;
    while (true) {
        Run run(shape, mishap, choices, states_seen, situations, stacks);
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

/// Messages of one slot, and of two and three, so that they wrap round, are too long to fit together, and fill the buffer.
const std::vector<Shape>& shapes() {
    static const std::vector<Shape> all{{2, {8, 8, 8, 8}}, {2, {56, 8, 56}}, {4, {113, 8, 56}}, {4, {56, 56, 8, 56}}};
    return all;
}

/// Every single value in the memory, set to each value that could be mistaken for right.
std::vector<Mishap> every_damage(const Shape& shape) {
    std::vector<Mishap> all;
    const int64_t slot_count = shape.slot_count;
    // Every position the messages reach, the same positions the next time round, and one more.
    int64_t most_positions = slot_count + 1;
    for (const int64_t length : shape.lengths) {
        most_positions += SharedRingBufferSenderPart::slots_for(length);
    }
    const auto add = [&all](const std::string& name, const std::function<void(SharedRingBufferForTest&)>& damage) { all.push_back({name, {damage}}); };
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
        add("the writer's flag" + to, [value](SharedRingBufferForTest& buffer) { buffer.sender_part().writer_waits_for_room.store(value); });
    }
    for (int64_t slot = 0; slot < slot_count; ++slot) {
        for (int64_t index = 0; index < SharedRingBufferSenderPart::words_in_slot; ++index) {
            const std::string word = "word " + std::to_string(index) + " of slot " + std::to_string(slot);
            // The first word may be a length. To the checks, any value of the others is as wrong as any other, but for one left from
            // an earlier message.
            const std::vector<uint64_t> values = index == 0 ? std::vector<uint64_t>{0, 8, 56, 112, 113, UINT64_MAX} : std::vector<uint64_t>{0};
            for (const uint64_t value : values) {
                add(word + " set to " + std::to_string(value),
                    [slot, index, value](SharedRingBufferForTest& buffer) { buffer.word(slot, index).store(value); });
            }
            add(word + " with one bit changed", [slot, index](SharedRingBufferForTest& buffer) { buffer.word(slot, index).fetch_xor(1U << 20U); });
            add(word + " copied from the slot before", [slot, index, slot_count](SharedRingBufferForTest& buffer) {
                buffer.word(slot, index).store(buffer.word((slot + slot_count - 1) % slot_count, index).load());
            });
        }
    }
    return all;
}

/// Every two of the values that decide which message is where and whether it is complete, damaged at one moment, as by one stray
/// write over several values, or each at a moment of its own.
std::vector<Mishap> every_two_damages(const Shape& shape, bool at_one_moment) {
    std::vector<Mishap> single;
    for (Mishap& mishap : every_damage(shape)) {
        // The content of messages is left out, because one damaged word is found whatever else is damaged.
        if (mishap.name.find("word") != 0 || mishap.name.find("word 0 ") == 0 || mishap.name.find("word 1 ") == 0) {
            single.push_back(std::move(mishap));
        }
    }
    std::vector<Mishap> all;
    for (const Mishap& first : single) {
        for (const Mishap& second : single) {
            const std::function<void(SharedRingBufferForTest&)> both = [change = first.damage.front(),
                                                                        change_after = second.damage.front()](SharedRingBufferForTest& buffer) {
                change(buffer);
                change_after(buffer);
            };
            Mishap mishap{first.name + " and then " + second.name, {both}, context_count, true};
            if (!at_one_moment) {
                mishap.damage = {first.damage.front(), second.damage.front()};
            }
            all.push_back(std::move(mishap));
        }
    }
    return all;
}

/// Tries every order with each mishap, several at once. Returns how many orders there were.
int64_t try_every_mishap(const Shape& shape, const std::vector<Mishap>& mishaps, int64_t& closed) {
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
                orders += try_every_order(shape, &mishaps.at(mishap), closed_here, situations);
                if (mishaps.at(mishap).strikes() == 1 &&
                    (!situations.all_awake || !situations.reader_asleep || !situations.writer_waiting || !situations.message_unfinished)) {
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

} // namespaces

class SharedRingBufferEveryOrderTest : public ::testing::TestWithParam<size_t> {};

TEST_P(SharedRingBufferEveryOrderTest, NothingIsLostMixedOrForgottenInAnyOrder) {
    Situations situations;
    int64_t closed = 0;
    RecordProperty("orders", std::to_string(try_every_order(shapes().at(GetParam()), nullptr, closed, situations)));
    EXPECT_EQ(closed, 0);
}

TEST_P(SharedRingBufferEveryOrderTest, WhateverWasCompleteWhenTheWriterDiedAtAnyPointIsTaken) {
    int64_t closed = 0;
    const int64_t orders = try_every_mishap(shapes().at(GetParam()), {{"the writer's program dead", {}}}, closed);
    EXPECT_GT(closed, 0);
    RecordProperty("orders", std::to_string(orders));
}

TEST_P(SharedRingBufferEveryOrderTest, AThreadThatStopsForEverAtAnyPointHoldsUpNothingUnnoticed) {
    std::vector<Mishap> mishaps;
    for (size_t index = 0; index < context_count; ++index) {
        mishaps.push_back({"context " + std::to_string(index) + " stopped for ever", {}, index});
    }
    int64_t closed = 0;
    const int64_t orders = try_every_mishap(shapes().at(GetParam()), mishaps, closed);
    EXPECT_GT(closed, 0);
    RecordProperty("orders", std::to_string(orders));
}

TEST_P(SharedRingBufferEveryOrderTest, NoSingleDamageAtAnyPointLosesOrMixesAMessageOrStopsTheConnectionUnnoticed) {
    const Shape& shape = shapes().at(GetParam());
    int64_t closed = 0;
    const int64_t orders = try_every_mishap(shape, every_damage(shape), closed);
    EXPECT_GT(closed, 0);
    RecordProperty("orders", std::to_string(orders));
}

INSTANTIATE_TEST_SUITE_P(EveryShape, SharedRingBufferEveryOrderTest, ::testing::Range(size_t{0}, shapes().size()));

namespace {

/// Two values damaged may stop the connection without anyone noticing: a mark, and the reserved position that would show that a
/// message is missing. They must still never pass off anything as the next message that is not.
void try_every_two_damages(bool at_one_moment) {
    const Shape shape{2, {8, 8, 8}};
    int64_t closed = 0;
    const int64_t orders = try_every_mishap(shape, every_two_damages(shape, at_one_moment), closed);
    EXPECT_GT(closed, 0);
    ::testing::Test::RecordProperty("orders", std::to_string(orders));
}

} // namespaces

TEST(SharedRingBufferEveryOrderTwoDamagesTest, NoTwoDamagesAtOneMomentPassOffAnythingAsAMessageThatIsNot) {
    constexpr bool at_one_moment = true;
    try_every_two_damages(at_one_moment);
}

/// It takes a minute and a half with 16 threads, so it is left out of every build, and run on purpose with
/// --gtest_also_run_disabled_tests when the ring buffer is changed.
TEST(SharedRingBufferEveryOrderTwoDamagesTest, DISABLED_NoTwoDamagesAtMomentsOfTheirOwnPassOffAnythingAsAMessageThatIsNot) {
    constexpr bool at_one_moment = false;
    try_every_two_damages(at_one_moment);
}

} // namespaces
