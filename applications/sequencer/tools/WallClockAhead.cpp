// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// A test library that makes one process read a wall clock that is ahead of the machine's, by as long as the test asks.
//
// It exists so that a test need not sit through a wait that the process measures by the wall clock. The sequencer
// cancels the orders of a session that has ended once the session's grace period has passed since the time in the WAL
// record of its end. ha_test.py starts a sequencer on a copy of a scenario's WAL and needs those cancels written before
// it goes on, and with the sequencer's clock ahead they are due at once.
//
// Only the wall clock is changed. The steady clock, which timers, leases and time limits use, is passed straight
// through, so the process runs at its usual speed.
//
// It is loaded into a process with LD_PRELOAD, and is configured by an environment variable. Without it, the library
// changes nothing:
//
//   PUBSUB_TEST_WALL_CLOCK_AHEAD_SECONDS   how many seconds ahead of the machine's clock the process's is.
//
// It is not for use in a live venue.

#include <dlfcn.h>

#include <cerrno>
#include <cstdlib>
#include <ctime>

namespace {

using ClockFunction = int (*)(clockid_t, struct timespec*);

struct Configuration {
    time_t seconds_ahead{0};
    ClockFunction real_clock{nullptr};
};

// Read once, on the first reading of a clock. A function-local static is initialised exactly once even when several
// threads read a clock at the same moment.
const Configuration& configuration() {
    static const Configuration loaded = [] {
        Configuration result;
        const char* ahead = std::getenv("PUBSUB_TEST_WALL_CLOCK_AHEAD_SECONDS");
        result.seconds_ahead = ahead == nullptr ? 0 : std::strtol(ahead, nullptr, 10);
        result.real_clock = reinterpret_cast<ClockFunction>(dlsym(RTLD_NEXT, "clock_gettime"));
        return result;
    }();
    return loaded;
}

} // namespaces

extern "C" int clock_gettime(clockid_t clock, struct timespec* now) {
    const Configuration& config = configuration();
    if (config.real_clock == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    const int result = config.real_clock(clock, now);
    if (result == 0 && clock == CLOCK_REALTIME) {
        now->tv_sec += config.seconds_ahead;
    }
    return result;
}
