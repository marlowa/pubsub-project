// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cerrno>
#include <cstddef>
#include <cstdint>

#include <memory>
#include <string>
#include <tuple>
#include <utility>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fmt/format.h>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedMemory.hpp>
#include <pubsub_itc_fw/StringUtils.hpp>

namespace pubsub_itc_fw {

namespace {

// The value of F_SEAL_FUTURE_WRITE, which Linux has had since 5.1 and older system headers do not name.
constexpr int seal_future_write = 0x0010;
constexpr int seals = F_SEAL_SHRINK | F_SEAL_GROW | seal_future_write | F_SEAL_SEAL;

std::string reason(const char* call) {
    return fmt::format("{}: {}", call, StringUtils::get_errno_string());
}

} // namespaces

SharedMemory::~SharedMemory() {
    if (address_ != nullptr) {
        munmap(address_, static_cast<size_t>(bytes_));
    }
    close(descriptor_);
}

std::tuple<std::unique_ptr<SharedMemory>, std::string> SharedMemory::create(int64_t bytes) {
    if (bytes > most_bytes) {
        return {nullptr, fmt::format("{} bytes is more than the {} that may be asked for", bytes, most_bytes)};
    }
    const int64_t size = whole_pages(bytes);
    const int descriptor = memfd_create("shared_ring_buffer", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (descriptor == -1) {
        return {nullptr, reason("memfd_create")};
    }
    std::unique_ptr<SharedMemory> memory(new SharedMemory(descriptor));
    int result = -1;
    do {
        result = fallocate(descriptor, 0, 0, size);
    } while (result == -1 && errno == EINTR);
    if (result == -1) {
        return {nullptr, reason("fallocate")};
    }
    // MAP_POPULATE touches every page now, so that no message waits for one to be mapped.
    void* address = mmap(nullptr, static_cast<size_t>(size), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, descriptor, 0);
    if (address == MAP_FAILED) {
        return {nullptr, reason("mmap")};
    }
    memory->address_ = address;
    memory->bytes_ = size;
    memory->made_here_ = true;
    // After the mapping, which F_SEAL_FUTURE_WRITE would refuse.
    if (fcntl(descriptor, F_ADD_SEALS, seals) == -1) {
        return {nullptr, reason("sealing the memory")};
    }
    return {std::move(memory), ""};
}

std::tuple<std::unique_ptr<SharedMemory>, std::string> SharedMemory::accept(int descriptor, int64_t bytes) {
    const int64_t size = whole_pages(bytes);
    if (descriptor < 0) {
        throw PreconditionAssertion("SharedMemory: there is no descriptor to accept", __FILE__, __LINE__);
    }
    std::unique_ptr<SharedMemory> memory(new SharedMemory(descriptor));
    // Only memory made with memfd_create, or a file in a file system that is memory, can have seals.
    const int found = fcntl(descriptor, F_GET_SEALS);
    if (found == -1) {
        return {nullptr, reason("not memory that can be sealed")};
    }
    if (found != seals) {
        return {nullptr, fmt::format("the memory has the seals {:#x} and not {:#x}", found, seals)};
    }
    struct stat status {};
    if (fstat(descriptor, &status) == -1) {
        return {nullptr, reason("fstat")};
    }
    // Looked at after the seals, which stop it changing.
    if (status.st_size != size) {
        return {nullptr, fmt::format("the memory has {} bytes and not {}", status.st_size, size)};
    }
    // Pages never taken from the operating system would be taken as they are read, and could then not be had.
    if (static_cast<int64_t>(status.st_blocks) * 512 < size) {
        return {nullptr, "part of the memory has not been taken from the operating system"};
    }
    void* address = mmap(nullptr, static_cast<size_t>(size), PROT_READ, MAP_SHARED | MAP_POPULATE, descriptor, 0);
    if (address == MAP_FAILED) {
        return {nullptr, reason("mmap")};
    }
    memory->address_ = address;
    memory->bytes_ = size;
    return {std::move(memory), ""};
}

void* SharedMemory::writable() {
    if (!made_here_) {
        throw PreconditionAssertion("SharedMemory: only the program that made the memory may write it", __FILE__, __LINE__);
    }
    return address_;
}

int64_t SharedMemory::whole_pages(int64_t bytes) {
    if (bytes < 1) {
        throw PreconditionAssertion("SharedMemory: there must be at least one byte", __FILE__, __LINE__);
    }
    const auto page = static_cast<int64_t>(sysconf(_SC_PAGESIZE));
    return (bytes + page - 1) / page * page;
}

} // namespaces
