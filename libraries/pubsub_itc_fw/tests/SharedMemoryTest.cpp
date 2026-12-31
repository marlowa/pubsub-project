// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <csignal> // IWYU pragma: keep
#include <cstdint>

#include <memory>
#include <string>

#include <fcntl.h>
#include <linux/falloc.h>
// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for SIGXFSZ, which <csignal> does not declare
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedMemory.hpp>

namespace pubsub_itc_fw::tests {

namespace {

constexpr int64_t bytes = 64 * 1024;

/// What the other program would have received.
int passed_on(int descriptor) {
    return fcntl(descriptor, F_DUPFD_CLOEXEC, 0);
}

bool is_open(int descriptor) {
    return fcntl(descriptor, F_GETFD) != -1;
}

/// The reason accept gives for refusing a descriptor, which it must also close.
std::string refusal_of(int descriptor) {
    auto [memory, reason] = SharedMemory::accept(descriptor, bytes);
    EXPECT_EQ(memory, nullptr);
    EXPECT_FALSE(is_open(descriptor));
    return reason;
}

/// Memory with everything right but the seals.
int with_seals(int seals) {
    const int descriptor = memfd_create("test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    EXPECT_EQ(fallocate(descriptor, 0, 0, bytes), 0);
    EXPECT_EQ(fcntl(descriptor, F_ADD_SEALS, seals), 0);
    return descriptor;
}

} // namespaces

TEST(SharedMemoryTest, WhatOneWritesTheOtherReads) {
    auto [made, make_reason] = SharedMemory::create(bytes);
    ASSERT_NE(made, nullptr) << make_reason;
    auto [accepted, accept_reason] = SharedMemory::accept(passed_on(made->descriptor()), bytes);
    ASSERT_NE(accepted, nullptr) << accept_reason;
    EXPECT_EQ(made->bytes(), bytes);
    EXPECT_EQ(accepted->bytes(), bytes);
    auto* written = static_cast<uint8_t*>(made->writable());
    const auto* read = static_cast<const uint8_t*>(accepted->readable());
    for (int64_t index = 0; index < bytes; ++index) {
        ASSERT_EQ(read[index], 0);
    }
    written[bytes - 1] = 42;
    EXPECT_EQ(read[bytes - 1], 42);
    EXPECT_THROW((void)accepted->writable(), PreconditionAssertion);
}

TEST(SharedMemoryTest, TheMemoryOutlivesTheProgramThatMadeItForTheOneThatReadsIt) {
    auto [made, make_reason] = SharedMemory::create(bytes);
    ASSERT_NE(made, nullptr) << make_reason;
    auto [accepted, accept_reason] = SharedMemory::accept(passed_on(made->descriptor()), bytes);
    ASSERT_NE(accepted, nullptr) << accept_reason;
    static_cast<uint8_t*>(made->writable())[7] = 42;
    const int descriptor = made->descriptor();
    made.reset();
    EXPECT_FALSE(is_open(descriptor));
    EXPECT_EQ(static_cast<const uint8_t*>(accepted->readable())[7], 42);
}

TEST(SharedMemoryTest, NothingCanChangeItsSizeOrMapItForWritingOrTakeOffTheSeals) {
    auto [made, make_reason] = SharedMemory::create(bytes);
    ASSERT_NE(made, nullptr) << make_reason;
    const int descriptor = made->descriptor();
    EXPECT_EQ(ftruncate(descriptor, bytes / 2), -1);
    EXPECT_EQ(ftruncate(descriptor, bytes * 2), -1);
    EXPECT_EQ(fallocate(descriptor, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0, bytes / 2), -1);
    const uint8_t value = 1;
    EXPECT_EQ(pwrite(descriptor, &value, 1, 0), -1);
    EXPECT_EQ(mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, descriptor, 0), MAP_FAILED);
    void* read_only = mmap(nullptr, bytes, PROT_READ, MAP_SHARED, descriptor, 0);
    ASSERT_NE(read_only, MAP_FAILED);
    EXPECT_EQ(mprotect(read_only, bytes, PROT_READ | PROT_WRITE), -1);
    munmap(read_only, bytes);
    EXPECT_EQ(fcntl(descriptor, F_ADD_SEALS, F_SEAL_WRITE), -1);
}

TEST(SharedMemoryTest, AProgramThatWritesWhereItMayOnlyReadIsStoppedAndNothingChanges) {
    auto [made, make_reason] = SharedMemory::create(bytes);
    ASSERT_NE(made, nullptr) << make_reason;
    auto [accepted, accept_reason] = SharedMemory::accept(passed_on(made->descriptor()), bytes);
    ASSERT_NE(accepted, nullptr) << accept_reason;
    const auto child = fork();
    ASSERT_NE(child, -1);
    if (child == 0) {
        // A sanitizer would otherwise report the signal and exit.
        std::signal(SIGSEGV, SIG_DFL);
        *static_cast<volatile uint8_t*>(const_cast<void*>(accepted->readable())) = 1;
        _exit(0);
    }
    int status = 0;
    ASSERT_EQ(waitpid(child, &status, 0), child);
    // glibc defines WIFSIGNALED and WTERMSIG in its own internal headers, which are not to be included
    // NOLINTBEGIN(misc-include-cleaner)
    ASSERT_TRUE(WIFSIGNALED(status));
    EXPECT_EQ(WTERMSIG(status), SIGSEGV);
    // NOLINTEND(misc-include-cleaner)
    EXPECT_EQ(static_cast<const uint8_t*>(accepted->readable())[0], 0);
}

TEST(SharedMemoryTest, MemoryWithAnyOfTheSealsMissingIsRefused) {
    constexpr int future_write = 0x0010;
    constexpr int all = F_SEAL_SHRINK | F_SEAL_GROW | future_write | F_SEAL_SEAL;
    for (const int missing : {F_SEAL_SHRINK, F_SEAL_GROW, future_write, F_SEAL_SEAL}) {
        EXPECT_NE(refusal_of(with_seals(all & ~missing)).find("seals"), std::string::npos) << missing;
    }
    // The same memory with all of them is accepted, so it was the seal that was missed.
    auto [memory, reason] = SharedMemory::accept(with_seals(all), bytes);
    EXPECT_NE(memory, nullptr) << reason;
}

TEST(SharedMemoryTest, MemoryOfAnotherSizeIsRefused) {
    for (const int64_t other : {int64_t{1}, bytes / 2, bytes * 2}) {
        auto [made, reason] = SharedMemory::create(other);
        ASSERT_NE(made, nullptr) << reason;
        EXPECT_NE(refusal_of(passed_on(made->descriptor())).find("bytes and not"), std::string::npos) << other;
    }
}

TEST(SharedMemoryTest, MemoryNotYetTakenFromTheOperatingSystemIsRefused) {
    const int descriptor = memfd_create("test", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    ASSERT_EQ(ftruncate(descriptor, bytes), 0);
    ASSERT_EQ(fcntl(descriptor, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | 0x0010 | F_SEAL_SEAL), 0);
    EXPECT_NE(refusal_of(descriptor).find("has not been taken"), std::string::npos);
}

TEST(SharedMemoryTest, WhatIsNotMemoryIsRefused) {
    int ends[2]{-1, -1};
    ASSERT_EQ(pipe2(ends, O_CLOEXEC), 0);
    EXPECT_NE(refusal_of(ends[0]).find("not memory"), std::string::npos);
    close(ends[1]);
    EXPECT_NE(refusal_of(open("/proc/self/exe", O_RDONLY | O_CLOEXEC)).find("not memory"), std::string::npos);
    EXPECT_NE(refusal_of(open("/dev/zero", O_RDWR | O_CLOEXEC)).find("not memory"), std::string::npos);
}

TEST(SharedMemoryTest, MoreThanTheMostIsRefusedBeforeAnyIsTaken) {
    auto [memory, reason] = SharedMemory::create(SharedMemory::most_bytes + 1);
    EXPECT_EQ(memory, nullptr);
    EXPECT_NE(reason.find("more than"), std::string::npos) << reason;
}

TEST(SharedMemoryTest, MemoryThatCannotBeHadIsAReasonAndNothingIsLeftOpen) {
    // The operating system is made to refuse by a limit on the size of a file, and never by using up the memory of the machine.
    rlimit before{};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &before), 0);
    rlimit small = before;
    small.rlim_cur = 4096;
    auto* handler_before = std::signal(SIGXFSZ, SIG_IGN);
    const int next_descriptor = passed_on(STDERR_FILENO);
    close(next_descriptor);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &small), 0);
    auto [memory, reason] = SharedMemory::create(bytes);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &before), 0);
    std::signal(SIGXFSZ, handler_before);
    EXPECT_EQ(memory, nullptr);
    EXPECT_NE(reason.find("fallocate"), std::string::npos) << reason;
    EXPECT_FALSE(is_open(next_descriptor));
}

TEST(SharedMemoryTest, NoMemoryAndNoDescriptorAreMistakesOfTheCaller) {
    EXPECT_THROW((void)SharedMemory::create(0), PreconditionAssertion);
    EXPECT_THROW((void)SharedMemory::accept(-1, bytes), PreconditionAssertion);
}

} // namespaces
