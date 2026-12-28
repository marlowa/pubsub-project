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
 * @brief Whether this program was built with AddressSanitizer.
 *
 * GCC defines `__SANITIZE_ADDRESS__` when it compiles with `-fsanitize=address`.
 */
#if defined(__SANITIZE_ADDRESS__)
inline constexpr bool built_with_address_sanitizer = true;
#else
inline constexpr bool built_with_address_sanitizer = false;
#endif

/**
 * @brief Whether locking memory into RAM does nothing in this build: true in the ThreadSanitizer and AddressSanitizer
 *        builds. A test that locks memory and checks the result starts by checking this, and skips itself with
 *        memory_locking_does_nothing_reason.
 *
 * Both sanitizers replace `mlock`, `mlockall`, `munlock` and `munlockall` with functions that do nothing and report
 * success, because each keeps a large area of memory of its own beside the program's, which locking would have to take
 * in too. ThreadSanitizer says so when run with `TSAN_OPTIONS=verbosity=1`: "ThreadSanitizer ignores
 * mlock/mlockall/munlock/munlockall". Under AddressSanitizer a page the program asked to lock shows 0 kB in the
 * kernel's count of locked memory, `VmLck`. So in those builds nothing is ever locked, and a lowered limit on locked
 * memory never makes locking fail.
 */
inline constexpr bool memory_locking_does_nothing = built_with_thread_sanitizer || built_with_address_sanitizer;

/// The reason a test that locks memory into RAM skips itself where memory_locking_does_nothing.
inline constexpr const char* memory_locking_does_nothing_reason =
    "ThreadSanitizer and AddressSanitizer replace mlock and munlock with functions that do nothing and report success, so this build cannot "
    "lock memory";

} // namespaces
