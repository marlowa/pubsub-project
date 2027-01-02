#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

#include <memory>
#include <string>
#include <tuple>

namespace pubsub_itc_fw {

/** @ingroup messaging_subsystem */

/**
 * @brief A piece of memory that two programs on the same machine can both see. One of them writes to it, and the other can only read it.
 *
 * **What it is for.** Two programs normally cannot see each other's memory. To exchange messages without going through
 * the operating system for each one, they need a piece of memory that both can see. This class makes such a piece of memory, or
 * accepts one that another program has made. It knows nothing about what is stored there: that is the work of the ring buffer classes.
 *
 * **How it is used.** The program that will write calls create(). Linux identifies the memory to it by a file descriptor, which
 * descriptor() returns. The program passes that descriptor to the other program over a Unix domain socket, which is able to carry descriptors.
 * The other program gives the descriptor it received to accept(), and can then read what the first one writes.
 *
 * **When the memory is released.** The memory has no name and no file. Linux releases it when neither program has it
 * any longer, even if both were killed, so nothing is ever left behind to be cleaned up.
 *
 * **Why it is sealed.** If one program could make the memory smaller while the other was reading it, Linux would kill the reader at the moment it
 * touched the part that had gone. To prevent that, create() seals the memory. A seal is a promise kept by Linux itself: from then on
 * it refuses any attempt by any program to change the size of the memory, or to gain the right to write to it. A seal cannot be removed.
 * accept() refuses memory that does not have all of these seals, so a program never has to trust the one that made it.
 *
 * **When something goes wrong.** create() and accept() return the reason, and do not throw. Not having the memory is no disaster, because
 * the two programs can use a socket instead.
 *
 * The design, and the reasons for it, are in docs/framework/shared_memory_between_programs.md, under "The memory".
 */
class SharedMemory {
  public:
    /// The most that may be asked for. The operating system sets no limit of its own on such memory, and would go on giving it
    /// out until the machine had none left.
    static constexpr int64_t most_bytes = int64_t{1024} * 1024 * 1024;

    /// Unmaps the memory and closes the descriptor.
    ~SharedMemory();
    SharedMemory(const SharedMemory&) = delete;
    SharedMemory& operator=(const SharedMemory&) = delete;

    /**
     * @brief Makes memory for this program to write, all zero. All of it is taken from the operating system at once, so that a shortage
     *        is found here and not later.
     * @param[in] bytes How much, at least 1 and at most most_bytes. Rounded up to whole pages.
     * @return The memory, or null and the reason.
     */
    [[nodiscard]] static std::tuple<std::unique_ptr<SharedMemory>, std::string> create(int64_t bytes);

    /**
     * @brief Maps, for reading only, memory made by another program. Everything about it is checked before it is mapped.
     * @param[in] descriptor The descriptor received. This takes it over, and closes it whatever happens.
     * @param[in] bytes How much memory there should be, as given to create.
     * @return The memory, or null and what was wrong.
     */
    [[nodiscard]] static std::tuple<std::unique_ptr<SharedMemory>, std::string> accept(int descriptor, int64_t bytes);

    /// The memory of the program that made it. Throws PreconditionAssertion in the program that only reads it.
    [[nodiscard]] void* writable();

    [[nodiscard]] const void* readable() const {
        return address_;
    }

    /// How much there is, in whole pages.
    [[nodiscard]] int64_t bytes() const {
        return bytes_;
    }

    /// To pass to the other program.
    [[nodiscard]] int descriptor() const {
        return descriptor_;
    }

  private:
    explicit SharedMemory(int descriptor) : descriptor_(descriptor) {}

    [[nodiscard]] static int64_t whole_pages(int64_t bytes);

    int descriptor_;
    void* address_{nullptr};
    int64_t bytes_{0};
    bool made_here_{false};
};

} // namespaces
