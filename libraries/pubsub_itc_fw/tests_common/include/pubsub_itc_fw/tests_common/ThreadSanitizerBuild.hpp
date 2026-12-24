#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

namespace pubsub_itc_fw::tests_common {

/**
 * @brief Whether this program was built with ThreadSanitizer.
 *
 * ThreadSanitizer adds checking code around every memory access, which makes a program several times slower, and keeps
 * records of its own about the program's memory, which take page faults of their own. A test with a limit on time,
 * speed or page faults uses this to choose a limit measured under ThreadSanitizer.
 *
 * A few tests cannot pass in the ThreadSanitizer build whatever the code they test does, because of what
 * ThreadSanitizer itself does to the program. Each such test starts by checking this, and skips itself with its reason,
 * so that GoogleTest prints the skip and the reason in every run of that build and the test is not silently lost.
 * These tests go on running in every other build.
 *
 * GCC defines `__SANITIZE_THREAD__` when it compiles with `-fsanitize=thread`.
 */
#if defined(__SANITIZE_THREAD__)
inline constexpr bool built_with_thread_sanitizer = true;
#else
inline constexpr bool built_with_thread_sanitizer = false;
#endif

/**
 * @brief The reason a test that locks memory into RAM skips itself in the ThreadSanitizer build.
 *
 * ThreadSanitizer replaces `mlock`, `mlockall`, `munlock` and `munlockall` with functions that do nothing and report
 * success. Run with `TSAN_OPTIONS=verbosity=1`, it says so: "ThreadSanitizer ignores mlock/mlockall/munlock/munlockall".
 * So in that build nothing is ever locked, and a lowered limit on locked memory never makes locking fail.
 */
inline constexpr const char* thread_sanitizer_ignores_memory_locking =
    "ThreadSanitizer replaces mlock and munlock with functions that do nothing and report success, so this build cannot lock memory";

} // namespaces
