// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <csignal> // IWYU pragma: keep
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <ios>
#include <iterator>
#include <optional>
#include <string>

// NOLINTNEXTLINE(hicpp-deprecated-headers,modernize-deprecated-headers) -- for POSIX's kill, which <csignal> does not declare
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <pubsub_itc_fw/ExclusiveUse.hpp>
#include <pubsub_itc_fw/FileInUseException.hpp>
#include <pubsub_itc_fw/FileOpenMode.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/MappedRecordRing.hpp>
#include <pubsub_itc_fw/MappedSlotStore.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalWriter.hpp>

namespace pubsub_itc_fw::tests {

class ExclusiveUseTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = std::filesystem::path("test_scratch") / ("exclusive_use_" + std::to_string(::getpid()));
        std::filesystem::create_directories(directory_);
        file_ = (directory_ / "program.log").string();
    }

    void TearDown() override {
        std::filesystem::remove_all(directory_);
    }

    static std::string contents_of(const std::string& path) {
        std::ifstream file(path);
        return std::string{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    }

    std::filesystem::path directory_;
    std::string file_;
};

TEST_F(ExclusiveUseTest, ASecondHolderIsRefusedUntilTheFirstHasFinished) {
    std::optional<ExclusiveUse> first;
    first.emplace(file_);
    try {
        const ExclusiveUse second(file_);
        FAIL() << "a second holder was accepted";
    } catch (const FileInUseException& refused) {
        EXPECT_NE(std::string{refused.what()}.find("is in use by another program"), std::string::npos) << refused.what();
    }
    first.reset();
    EXPECT_NO_THROW(const ExclusiveUse third(file_));
}

TEST_F(ExclusiveUseTest, ADirectoryCanBeHeld) {
    const ExclusiveUse first(directory_.string());
    EXPECT_THROW(const ExclusiveUse second(directory_.string()), FileInUseException);
}

TEST_F(ExclusiveUseTest, NothingIsHeldOnceAProgramHasBeenKilled) {
    int ready[2] = {-1, -1};
    ASSERT_EQ(::pipe(ready), 0);
    const auto child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        const ExclusiveUse held(file_);
        const auto written = ::write(ready[1], "x", 1);
        static_cast<void>(written);
        ::pause();
        ::_exit(0);
    }
    char byte = 0;
    ASSERT_EQ(::read(ready[0], &byte, 1), 1);
    EXPECT_THROW(const ExclusiveUse refused(file_), FileInUseException);
    ::kill(child, SIGKILL);
    int status = 0;
    ASSERT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_NO_THROW(const ExclusiveUse accepted(file_));
    ::close(ready[0]);
    ::close(ready[1]);
}

// The log of a running program is not emptied by a second one, which is told why it cannot start before it has a logger.
TEST_F(ExclusiveUseTest, ARunningProgramsLogIsNotEmptied) {
    EXPECT_EQ(QuillLogger::ensure_log_file_writable(file_), "");
    const QuillLogger running(file_, FileOpenMode{FileOpenMode::Truncate}, FwLogLevel::Info, FwLogLevel::Critical);
    std::ofstream(file_, std::ios::app) << "what the running program has logged";
    EXPECT_NE(QuillLogger::ensure_log_file_writable(file_).find("is in use by another program"), std::string::npos);
    EXPECT_THROW(const QuillLogger second(file_, FileOpenMode{FileOpenMode::Truncate}, FwLogLevel::Info, FwLogLevel::Critical), FileInUseException);
    EXPECT_NE(contents_of(file_).find("what the running program has logged"), std::string::npos);
}

TEST_F(ExclusiveUseTest, AWalHasOneWriter) {
    constexpr size_t segment_size = 64 * 1024;
    WalWriter running;
    running.open(directory_.string(), segment_size, WalPosition{0, 0});
    WalWriter second;
    EXPECT_THROW(second.open(directory_.string(), segment_size, WalPosition{0, 0}), FileInUseException);
    running.close();
    EXPECT_NO_THROW(second.open(directory_.string(), segment_size, WalPosition{0, 0}));
}

TEST_F(ExclusiveUseTest, TheOpenOrdersAndTheReportsHaveOneProgram) {
    const std::string store_file = (directory_ / "orders").string();
    MappedSlotStore store;
    store.open(store_file, 64, 16);
    MappedSlotStore second_store;
    EXPECT_THROW(second_store.open(store_file, 64, 16), FileInUseException);
    store.close();
    EXPECT_NO_THROW(second_store.open(store_file, 64, 16));

    const std::string ring_file = (directory_ / "reports").string();
    MappedRecordRing ring;
    ring.open(ring_file, 4096, 1);
    MappedRecordRing second_ring;
    EXPECT_THROW(second_ring.open(ring_file, 4096, 1), FileInUseException);
    ring.close();
    EXPECT_NO_THROW(second_ring.open(ring_file, 4096, 1));
}

} // namespaces
