#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <memory>

#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>

namespace pubsub_itc_fw::tests_common {

/**
 * @brief An object a test sends in an inter-thread message with carry(), which counts how many such objects have been
 *        destroyed.
 *
 * A message that carries an object and is dropped without being delivered must destroy the object (BUG-0390). A test
 * shows that it did by the count going up by one, and that a delivered message did not by the count staying where it
 * was until the receiver takes the object with take_carried().
 *
 * The count is not atomic: the tests that use it make and drop the messages on one thread.
 */
struct CountedCarriedObject {
    /// Identifies an inter-thread message as carrying a CountedCarriedObject (take_carried()).
    static constexpr uint32_t marker = 0x4343'4f31; // "CCO1"

    /// How many CountedCarriedObjects have been destroyed since the count was last set to zero.
    inline static int destroyed = 0;

    uint32_t identity{marker};

    ~CountedCarriedObject() {
        ++destroyed;
    }
    CountedCarriedObject() = default;
    CountedCarriedObject(const CountedCarriedObject&) = delete;
    CountedCarriedObject& operator=(const CountedCarriedObject&) = delete;
    CountedCarriedObject(CountedCarriedObject&&) = delete;
    CountedCarriedObject& operator=(CountedCarriedObject&&) = delete;
};

/// A message from @p from that carries a new CountedCarriedObject, made by carry() as the venue's code makes one.
inline EventMessage message_carrying_a_counted_object(ThreadID from) {
    return carry(from, std::make_unique<CountedCarriedObject>());
}

} // namespaces
