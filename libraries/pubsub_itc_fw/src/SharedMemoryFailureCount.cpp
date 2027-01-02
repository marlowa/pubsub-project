// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

#include <algorithm>
#include <chrono>
#include <string>

#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>
#include <pubsub_itc_fw/SharedMemoryFailureCount.hpp>

namespace pubsub_itc_fw {

namespace {

const char* in_words(SharedMemoryFailure failure) {
    switch (failure) {
        case SharedMemoryFailure::WrongCheckValue:
            return "a message with the wrong check value";
        case SharedMemoryFailure::ImpossibleValue:
            return "a position, mark or length that cannot be right";
        case SharedMemoryFailure::MessageNotCompleted:
            return "a message not completed in time";
        case SharedMemoryFailure::FoundByTheOther:
            return "a failure found by the other program";
    }
    return "a failure of an unknown kind";
}

} // namespaces

SharedMemoryFailureCount::SharedMemoryFailureCount(int32_t most, std::chrono::nanoseconds within) : most_(most), within_(within) {
    if (most < 1) {
        throw PreconditionAssertion("SharedMemoryFailureCount: shared memory can be given up after one failure at the soonest", __FILE__, __LINE__);
    }
}

void SharedMemoryFailureCount::other_program_is(int64_t run) {
    if (!other_run_known_ || run != other_run_) {
        counted_.clear();
        given_up_ = false;
    }
    other_run_ = run;
    other_run_known_ = true;
}

void SharedMemoryFailureCount::count(SharedMemoryFailure failure, HighResolutionClock::time_point now) {
    if (given_up_) {
        return;
    }
    counted_.erase(std::remove_if(counted_.begin(), counted_.end(), [&](const Counted& earlier) { return now - earlier.when > within_; }), counted_.end());
    counted_.push_back(Counted{failure, now});
    given_up_ = counted_.size() >= static_cast<size_t>(most_);
}

std::string SharedMemoryFailureCount::description() const {
    std::string text;
    for (const Counted& one : counted_) {
        if (!text.empty()) {
            text += "; ";
        }
        text += in_words(one.failure);
    }
    return text;
}

} // namespaces
