// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// A test library that makes one process's fsync() of chosen files take as long as the test asks, as a disk that is
// busy with other work makes it.
//
// It exists to test that a component whose last-state file takes seconds to reach the disk goes on handling orders and
// renewing its lease meanwhile (BUG-0399). A disk that is really busy cannot be had on demand, and would slow every
// other file as well.
//
// It is loaded into a process with LD_PRELOAD, and is configured by environment variables. Without the first two, it
// passes every fsync straight through and does nothing else:
//
//   PUBSUB_TEST_SLOW_SYNC_FILES          text that the paths of the files to be slow contain, such as ".last_state".
//   PUBSUB_TEST_SLOW_SYNC_MILLISECONDS   how long to wait before each fsync of such a file.
//   PUBSUB_TEST_SLOW_SYNC_CONFIRMATION   optional: the path of a file the library creates at the first fsync it slows.
//
// The confirmation file is evidence, for the test, that the process really did meet a slow disk.
//
// It is not for use in a live venue.

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <string>
#include <string_view>
#include <thread>

namespace {

using SyncFunction = int (*)(int);

struct Configuration {
    std::string slow_files;
    std::chrono::milliseconds wait{0};
    std::string confirmation_path;
    SyncFunction real_sync{nullptr};
};

std::string environment_text(const char* name) {
    const char* value = std::getenv(name);
    return value == nullptr ? std::string{} : std::string{value};
}

// Read once, on the first fsync. A function-local static is initialised exactly once even when several threads sync at
// the same moment.
const Configuration& configuration() {
    static const Configuration loaded = [] {
        Configuration result;
        result.slow_files = environment_text("PUBSUB_TEST_SLOW_SYNC_FILES");
        result.wait = std::chrono::milliseconds{std::strtol(environment_text("PUBSUB_TEST_SLOW_SYNC_MILLISECONDS").c_str(), nullptr, 10)};
        result.confirmation_path = environment_text("PUBSUB_TEST_SLOW_SYNC_CONFIRMATION");
        result.real_sync = reinterpret_cast<SyncFunction>(dlsym(RTLD_NEXT, "fsync"));
        return result;
    }();
    return loaded;
}

bool is_to_be_slow(int file_descriptor, const Configuration& config) {
    if (config.slow_files.empty() || config.wait.count() <= 0) {
        return false;
    }
    std::array<char, 4096> path{};
    const std::string link = "/proc/self/fd/" + std::to_string(file_descriptor);
    const ssize_t length = readlink(link.c_str(), path.data(), path.size());
    return length > 0 && std::string_view(path.data(), static_cast<size_t>(length)).find(config.slow_files) != std::string_view::npos;
}

void confirm(const Configuration& config) {
    if (config.confirmation_path.empty()) {
        return;
    }
    const int confirmation = open(config.confirmation_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    if (confirmation >= 0) {
        close(confirmation);
    }
}

} // namespaces

extern "C" int fsync(int file_descriptor) {
    const Configuration& config = configuration();
    if (config.real_sync == nullptr) {
        errno = ENOSYS;
        return -1;
    }
    if (is_to_be_slow(file_descriptor, config)) {
        confirm(config);
        std::this_thread::sleep_for(config.wait);
    }
    return config.real_sync(file_descriptor);
}
