#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <utility>

#include <unistd.h>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief Owns a file descriptor, and closes it when this object is destroyed.
 *
 * Linux gives a program a number, called a file descriptor, for each file, socket or piece of shared memory that it has open. The program
 * must close each one when it has finished with it. A program that forgets to, perhaps on a path through the code that is
 * taken only after an error, slowly uses up all the descriptors it is allowed, and can then open nothing more. Keeping each descriptor in one of
 * these makes that mistake impossible, because it is closed on every path.
 *
 * It can be moved but not copied, because two owners would each close the same descriptor.
 */
class FileDescriptor {
  public:
    ~FileDescriptor() {
        reset();
    }
    FileDescriptor() = default;

    /// @param[in] descriptor The descriptor to take over, or -1 for none.
    explicit FileDescriptor(int descriptor) : descriptor_(descriptor) {}

    FileDescriptor(const FileDescriptor&) = delete;
    FileDescriptor& operator=(const FileDescriptor&) = delete;
    // NOLINTNEXTLINE(hicpp-noexcept-move,performance-noexcept-move-constructor) -- the project does not use noexcept
    FileDescriptor(FileDescriptor&& other) : descriptor_(other.release()) {}
    // NOLINTNEXTLINE(hicpp-noexcept-move,performance-noexcept-move-constructor) -- the project does not use noexcept
    FileDescriptor& operator=(FileDescriptor&& other) {
        if (this != &other) {
            reset();
            descriptor_ = other.release();
        }
        return *this;
    }

    [[nodiscard]] bool is_open() const {
        return descriptor_ != -1;
    }

    /// The descriptor, which this still owns, or -1 for none.
    [[nodiscard]] int get() const {
        return descriptor_;
    }

    /// Hands the descriptor to the caller, who must close it.
    [[nodiscard]] int release() {
        return std::exchange(descriptor_, -1);
    }

    /// Closes the descriptor, if there is one.
    void reset() {
        if (descriptor_ != -1) {
            close(descriptor_);
            descriptor_ = -1;
        }
    }

  private:
    int descriptor_{-1};
};

} // namespaces
