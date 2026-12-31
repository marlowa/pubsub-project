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
 * @brief A piece of memory of fixed size that one program writes and another, on the same machine, only reads
 *        (docs/framework/shared_memory_between_programs.md).
 *
 * The program that writes it makes it with create, and passes descriptor() to the other over a Unix domain socket. The
 * other gives what it received to accept. The memory has no name, and is gone when neither program has it.
 *
 * It is sealed, so that the operating system refuses anything that would change its size, or let a program map it
 * for writing after it was made. accept takes nothing that is not sealed in the same way.
 *
 * A failure is returned and not thrown, because the program then goes on with a socket instead.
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
