// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <utility>

#include <fmt/format.h>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/DeadlineTable.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/TimerType.hpp>

namespace pubsub_itc_fw {

DeadlineTable::DeadlineTable(QuillLogger& logger, std::string name, size_t expected_most_deadlines, std::chrono::microseconds tick)
    : logger_(logger), name_(std::move(name)), tick_(tick) {
    if (expected_most_deadlines < 1 || tick <= std::chrono::microseconds::zero()) {
        throw PreconditionAssertion(fmt::format("DeadlineTable {}: needs room for at least one deadline and a tick greater than zero, given {} and {} us",
                                                name_, expected_most_deadlines, tick.count()),
                                    __FILE__, __LINE__);
    }
    make_room_for(expected_most_deadlines);
}

void DeadlineTable::create_timer(ApplicationThread& owner) {
    if (timer_.is_valid()) {
        throw PreconditionAssertion(fmt::format("DeadlineTable {}: its timer is created once", name_), __FILE__, __LINE__);
    }
    timer_ = owner.create_timer(TimerType(TimerType::Recurring));
    owner_ = &owner;
}

DeadlineID DeadlineTable::add(std::chrono::microseconds delay, int64_t key) {
    if (free_slots_.empty()) {
        const size_t room = slots_.size() * 2;
        PUBSUB_LOG(logger_, FwLogLevel::Warning,
                   "DeadlineTable {}: holds {} deadlines, all it was made with room for; growing to {}, which allocates on this thread. Configure it "
                   "for more",
                   name_, entries_.size(), room);
        make_room_for(room);
        ++times_grown_;
    }
    const uint32_t slot = free_slots_.back();
    free_slots_.pop_back();
    const int64_t due_ns = HighResolutionClock::now().time_since_epoch().count() + std::chrono::duration_cast<std::chrono::nanoseconds>(delay).count();
    slots_[slot].position = static_cast<uint32_t>(entries_.size());
    entries_.push_back(Entry{due_ns, key, slot});
    if (!ticking_ && owner_ != nullptr) {
        owner_->start_timer(timer_, tick_);
        ticking_ = true;
    }
    return id_of(slot);
}

void DeadlineTable::remove(DeadlineID id) {
    if (!id.is_valid()) {
        return;
    }
    const auto value = static_cast<uint64_t>(id.get_value());
    const auto slot = static_cast<uint32_t>(value & std::numeric_limits<uint32_t>::max());
    const auto generation = static_cast<uint32_t>(value >> 32);
    if (slot >= slots_.size()) {
        throw PreconditionAssertion(fmt::format("DeadlineTable {}: asked to remove deadline id {}, which it did not give out", name_, id.get_value()), __FILE__,
                                    __LINE__);
    }
    if (slots_[slot].generation != generation) {
        return; // passed or removed already
    }
    remove_at(slots_[slot].position);
}

void DeadlineTable::remove_at(size_t index) {
    const uint32_t slot = entries_[index].slot;
    if (index + 1 != entries_.size()) {
        entries_[index] = entries_.back();
        slots_[entries_[index].slot].position = static_cast<uint32_t>(index);
    }
    entries_.pop_back();
    ++slots_[slot].generation;
    free_slots_.push_back(slot);
}

void DeadlineTable::make_room_for(size_t room) {
    if (room > std::numeric_limits<uint32_t>::max()) {
        throw PubSubItcException(fmt::format("DeadlineTable {}: cannot hold {} deadlines", name_, room));
    }
    const size_t first_new = slots_.size();
    slots_.resize(room);
    entries_.reserve(room);
    free_slots_.reserve(room);
    // Pushed from the highest, so that the lowest slots are given out first.
    for (size_t slot = room; slot > first_new; --slot) {
        free_slots_.push_back(static_cast<uint32_t>(slot - 1));
    }
}

void DeadlineTable::stop_ticking() {
    if (ticking_) {
        owner_->stop_timer(timer_);
        ticking_ = false;
    }
}

} // namespaces
