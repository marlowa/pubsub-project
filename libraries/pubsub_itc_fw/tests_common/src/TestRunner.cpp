// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>

#include <gtest/gtest.h>
#include <quill/backend/BackendOptions.h>

#include <quill/Backend.h>

#include <pubsub_itc_fw/tests_common/TestRunner.hpp>

namespace pubsub_itc_fw::tests_common {

int TestRunner::run_tests(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

} // namespaces

int main(int argc, char** argv) {
#ifndef USING_VALGRIND
    // Start Quill backend with synchronous options for tests
    // The quill backend is started using std::call_once, hence it has to be started here.
    quill::BackendOptions backend_options{}; // NOLINT(misc-const-correctness)
    backend_options.sleep_duration = std::chrono::nanoseconds{0};
    backend_options.sink_min_flush_interval = std::chrono::milliseconds{0};
    quill::Backend::start(backend_options);
#endif

    using namespace pubsub_itc_fw::tests_common;
    return TestRunner::run_tests(argc, argv);
}
