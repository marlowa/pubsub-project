#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <pubsub_itc_fw/DeadlineID.hpp>
#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/TimerID.hpp>

namespace pubsub_itc_fw {

class ApplicationThread;

/** @ingroup threading_subsystem */

/**
 * @brief The deadlines of things that come and go during the day, such as a member's session, kept by one thread and
 *        checked on one timer the thread created while it initialised.
 *
 * A thread creates its timers while it initialises and cannot create one once it is operational
 * (ApplicationThread::create_timer), because creating a timer takes the reactor's time on the path every order takes.
 * A session that arrives during the day therefore cannot have timers of its own. Its deadlines are kept here instead:
 * how long a member has to log on, when to send the next heartbeat, how long to wait for the authentication service.
 *
 * The table has one recurring timer. It runs while the table holds a deadline, ringing every tick, ten milliseconds
 * unless the table is made with another; each ring hands every deadline that has passed to the thread, and the timer is
 * stopped when the table is empty. Adding or removing a deadline sends nothing to the reactor, except that adding the
 * first starts the timer. A deadline is therefore met within one tick of when it falls due, which is precise enough for
 * deadlines counted in seconds. Finding the deadlines that have passed looks at each deadline held, which for the few
 * thousand sessions a thread holds takes microseconds once a tick.
 *
 * The storage for the deadlines is allocated when the table is made, for the most deadlines the thread expects to hold
 * at once. If more are added, the table grows to twice its size and logs at Warning, since growing allocates on the
 * thread during the day; a thread that sees that should be configured for more.
 *
 * Used by one thread only, the thread that created its timer.
 */
class DeadlineTable {
  public:
    /**
     * @brief Makes the table, with room for @p expected_most_deadlines deadlines at once.
     * @param[in] logger                  For the Warning logged when the table grows.
     * @param[in] name                    Names the table in that Warning.
     * @param[in] expected_most_deadlines The most deadlines the thread expects to hold at once. At least one.
     * @param[in] tick                    How often the table's timer rings while the table holds a deadline.
     *
     * @pre @p expected_most_deadlines is at least one and @p tick is greater than zero. Violating this throws
     *      PreconditionAssertion.
     */
    DeadlineTable(QuillLogger& logger, std::string name, size_t expected_most_deadlines, std::chrono::microseconds tick = std::chrono::milliseconds(10));

    DeadlineTable(const DeadlineTable& other) = delete;
    DeadlineTable& operator=(const DeadlineTable& other) = delete;

    /**
     * @brief Creates the table's timer, through @p owner, which then hands the timer's rings to on_timer.
     * @param[in] owner The thread that uses the table.
     *
     * @pre Called once, while @p owner initialises, as ApplicationThread::create_timer requires. Violating this throws
     *      PreconditionAssertion.
     */
    void create_timer(ApplicationThread& owner);

    /**
     * @brief Adds a deadline @p delay from now.
     * @param[in] delay How long from now the deadline falls due.
     * @param[in] key   A number of the caller's choosing, handed back when the deadline passes: what it is the deadline
     *                  of, such as the connection of the session it belongs to.
     * @return The deadline's id, to remove it by, and to recognise it when it passes.
     *
     * Starts the table's timer if the table was empty and its timer has been created.
     */
    [[nodiscard]] DeadlineID add(std::chrono::microseconds delay, int64_t key);

    /**
     * @brief Removes a deadline. A default-constructed id, or the id of a deadline that has passed or been removed, is
     *        ignored.
     * @param[in] id The deadline, as add returned it.
     *
     * @pre @p id was given out by this table. Violating this throws PreconditionAssertion.
     */
    void remove(DeadlineID id);

    /**
     * @brief Handles a ring of one of the thread's timers: if it is the table's, hands every deadline that has passed to
     *        @p handle, removing each before handing it over, and stops the timer if the table is then empty.
     * @param[in] timer  The timer that rang, as on_timer_event was given it.
     * @param[in] handle Called as handle(DeadlineID id, int64_t key) for each deadline that has passed. It may add and
     *                   remove deadlines; one it moves past in the table is found at the next ring instead.
     * @return Whether @p timer is the table's own.
     */
    template <typename Handler> bool on_timer(TimerID timer, Handler&& handle) {
        if (!timer_.is_valid() || timer != timer_) {
            return false;
        }
        take_passed(HighResolutionClock::now().time_since_epoch().count(), handle);
        if (entries_.empty()) {
            stop_ticking();
        }
        return true;
    }

    /**
     * @brief Hands every deadline that has passed by @p now_ns to @p handle, removing each first, as on_timer does.
     * @param[in] now_ns The time, in nanoseconds on HighResolutionClock.
     * @param[in] handle Called as handle(DeadlineID id, int64_t key) for each deadline that has passed.
     */
    template <typename Handler> void take_passed(int64_t now_ns, Handler&& handle) {
        size_t index = 0;
        while (index < entries_.size()) {
            if (entries_[index].due_ns > now_ns) {
                ++index;
                continue;
            }
            // The id is taken before removing, which raises the slot's generation and so changes the id it gives.
            const DeadlineID passed = id_of(entries_[index].slot);
            const int64_t key = entries_[index].key;
            // Removing moves the last deadline into this place, so the index is not advanced.
            remove_at(index);
            handle(passed, key);
        }
    }

    /// How many deadlines the table holds.
    [[nodiscard]] size_t size() const {
        return entries_.size();
    }

    /// How many times the table has grown beyond the room it was made with.
    [[nodiscard]] int64_t times_grown() const {
        return times_grown_;
    }

    /// The table's timer, invalid until create_timer is called.
    [[nodiscard]] TimerID timer() const {
        return timer_;
    }

  private:
    // A deadline held: when it falls due, in nanoseconds on HighResolutionClock, the caller's key, and the slot that
    // gives it its id.
    struct Entry {
        int64_t due_ns{0};
        int64_t key{0};
        uint32_t slot{0};
    };

    // What gives a deadline its id. A slot is given to one deadline at a time; when the deadline passes or is removed
    // the slot's generation goes up, so that its old id no longer matches, and the slot is free for another deadline.
    struct Slot {
        uint32_t generation{1};
        // Where in entries_ the slot's deadline is, while it has one.
        uint32_t position{0};
    };

    [[nodiscard]] DeadlineID id_of(uint32_t slot) const {
        return DeadlineID(static_cast<int64_t>(slots_[slot].generation) << 32 | static_cast<int64_t>(slot));
    }

    // Removes the deadline at entries_[index], moving the last deadline into its place, and frees its slot.
    void remove_at(size_t index);

    // Makes room for @p room deadlines in all.
    void make_room_for(size_t room);

    void stop_ticking();

    QuillLogger& logger_;
    const std::string name_;
    const std::chrono::microseconds tick_;
    ApplicationThread* owner_{nullptr};
    TimerID timer_{};
    bool ticking_{false};
    int64_t times_grown_{0};

    // The deadlines held, in no order.
    std::vector<Entry> entries_;
    std::vector<Slot> slots_;
    // The slots with no deadline, taken from the back.
    std::vector<uint32_t> free_slots_;
};

} // namespaces
