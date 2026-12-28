#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace pubsub_itc_fw {

/** @ingroup utilities_subsystem */

/**
 * @brief Typed flag controlling whether a connection or listener observes
 *        the inactivity timeout.
 *
 * Passed to InboundConnectionManager::register_inbound_listener(),
 * Reactor::register_inbound_listener(), and the InboundConnection constructor
 * to make call sites self-documenting.
 *
 * UseIdleTimeout is the normal setting: the reactor disconnects connections
 * that produce no traffic within the configured inactivity window.
 * BypassIdleTimeout is for long-lived framework-internal links that do not
 * exchange heartbeats and must never be torn down by the timeout. Nor are they closed
 * for taking nothing sent to them (ReactorConfiguration::peer_taking_nothing_maximum).
 */
class IdleTimeoutFlag {
  public:
    enum IdleTimeoutFlagTag : uint8_t { UseIdleTimeout = 0, BypassIdleTimeout = 1 };

    explicit IdleTimeoutFlag(IdleTimeoutFlagTag value) : value_{value} {}

    [[nodiscard]] bool is_equal(const IdleTimeoutFlag& rhs) const {
        return value_ == rhs.value_;
    }

    [[nodiscard]] bool is_equal(const IdleTimeoutFlagTag& rhs) const {
        return value_ == rhs;
    }

    [[nodiscard]] IdleTimeoutFlagTag value() const {
        return value_;
    }

  private:
    IdleTimeoutFlagTag value_;
};

inline bool operator==(const IdleTimeoutFlag& lhs, const IdleTimeoutFlag& rhs) {
    return lhs.is_equal(rhs);
}

inline bool operator==(const IdleTimeoutFlag& lhs, const IdleTimeoutFlag::IdleTimeoutFlagTag& rhs) {
    return lhs.is_equal(rhs);
}

inline bool operator==(const IdleTimeoutFlag::IdleTimeoutFlagTag& lhs, const IdleTimeoutFlag& rhs) {
    return rhs.is_equal(lhs);
}

} // namespaces
