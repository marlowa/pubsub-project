#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>

#include <pubsub_itc_fw/PubSubItcException.hpp>

namespace external_messaging {

/**
 * @brief A file descriptor that becomes readable when somebody writes to it, so that a thread waiting in epoll can be woken.
 *
 * It is shared by everything that writes to it, librdkafka's clients included, so that none of them can write to a number that
 * has been closed and given to another file.
 */
class WakeUpDescriptor {
  public:
    ~WakeUpDescriptor() {
        ::close(descriptor_);
    }

    WakeUpDescriptor() : descriptor_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {
        if (descriptor_ == -1) {
            throw pubsub_itc_fw::PubSubItcException("WakeUpDescriptor: eventfd failed");
        }
    }

    WakeUpDescriptor(const WakeUpDescriptor&) = delete;
    WakeUpDescriptor& operator=(const WakeUpDescriptor&) = delete;

    [[nodiscard]] int get() const {
        return descriptor_;
    }

    /// Makes the descriptor readable. Callable from any thread.
    void signal() const {
        // The only failure possible is that the counter is full, and then the descriptor is readable already.
        while (::eventfd_write(descriptor_, 1) == -1 && errno == EINTR) {}
    }

    /// Makes the descriptor unreadable until it is written to again.
    void clear() const {
        eventfd_t value = 0;
        // With nothing to read this fails, and the descriptor is as it should be.
        while (::eventfd_read(descriptor_, &value) == -1 && errno == EINTR) {}
    }

  private:
    int descriptor_;
};

} // namespaces
