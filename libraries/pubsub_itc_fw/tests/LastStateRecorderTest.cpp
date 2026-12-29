// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <sys/stat.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LastStateFile.hpp>
#include <pubsub_itc_fw/LastStateRecorder.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

namespace pubsub_itc_fw::tests {

namespace {

enum class Phase : int8_t { Open = 1, Closed = 2, EndOfDay = 3 };

std::string_view to_string(Phase phase) {
    switch (phase) {
        case Phase::Open:
            return "Open";
        case Phase::Closed:
            return "Closed";
        case Phase::EndOfDay:
            return "EndOfDay";
    }
    return "unknown";
}

constexpr int32_t trading_day = 20'261'119;

// A slow disk is stood in for by making the recorder's temporary file a named pipe: opening it to write waits until
// something opens it to read, which let_the_write_go_on() does.
class LastStateRecorderTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = tests_common::make_scratch_directory("last_state_recorder_test");
        path_ = directory_ + "/sequencer_primary.last_state";
    }
    void TearDown() override {
        std::filesystem::remove_all(directory_);
    }

    void make_the_next_write_wait() const {
        ASSERT_EQ(::mkfifo((path_ + ".tmp").c_str(), 0600), 0);
    }

    // The pipe cannot be flushed to a disk, so the write that waited fails once it goes on, and removes the pipe. The next
    // write makes an ordinary file.
    void let_the_write_go_on() const {
        const std::ifstream reader(path_ + ".tmp");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (std::filesystem::exists(path_ + ".tmp") && std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
    }

    [[nodiscard]] std::string phase_in_the_file() const {
        const std::optional<LastStateFile::Recorded> recorded = LastStateFile::read(path_);
        return recorded.has_value() ? recorded->phase : std::string{"nothing"};
    }

    [[nodiscard]] int errors_logged() {
        const std::lock_guard<std::mutex> guard(lines_mutex_);
        int count = 0;
        for (const std::string& line : lines_) {
            count += line.find("was not recorded") != std::string::npos ? 1 : 0;
        }
        return count;
    }

    std::string directory_;
    std::string path_;
    std::mutex lines_mutex_;
    std::vector<std::string> lines_;
    QuillLogger logger_{FwLogLevel::Info, [this](const std::string& line) {
                            const std::lock_guard<std::mutex> guard(lines_mutex_);
                            lines_.push_back(line);
                        }};
};

} // namespaces

TEST_F(LastStateRecorderTest, ThePhaseIsInTheFileOnceTheWaitReturns) {
    LastStateRecorder<Phase> recorder(logger_, LastStateFile(path_, trading_day), "TestLastState");
    recorder.record(Phase::Open);
    recorder.wait_until_written();
    EXPECT_EQ(phase_in_the_file(), "Open");
    recorder.record(Phase::Closed);
    recorder.wait_until_written();
    EXPECT_EQ(phase_in_the_file(), "Closed");
}

TEST_F(LastStateRecorderTest, WaitingWithNothingRecordedReturnsAtOnce) {
    const LastStateRecorder<Phase> recorder(logger_, LastStateFile(path_, trading_day), "TestLastState");
    recorder.wait_until_written();
    EXPECT_EQ(phase_in_the_file(), "nothing");
}

TEST_F(LastStateRecorderTest, RecordingDoesNotWaitForAWriteThatIsStuckAndTheLatestPhaseIsWrittenAfterIt) {
    make_the_next_write_wait();
    LastStateRecorder<Phase> recorder(logger_, LastStateFile(path_, trading_day), "TestLastState");
    const auto before = std::chrono::steady_clock::now();
    recorder.record(Phase::Open);
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{50}) << "recording a phase waited for the disk";
    // Long enough for the writer thread to have begun the write, so that the next two phases arrive during it.
    std::this_thread::sleep_for(std::chrono::milliseconds{300});
    const auto during = std::chrono::steady_clock::now();
    recorder.record(Phase::Closed);
    recorder.record(Phase::EndOfDay);
    EXPECT_LT(std::chrono::steady_clock::now() - during, std::chrono::milliseconds{50}) << "recording a phase waited for the write before it";
    EXPECT_EQ(phase_in_the_file(), "nothing");
    let_the_write_go_on();
    recorder.wait_until_written();
    EXPECT_EQ(phase_in_the_file(), "EndOfDay");
}

TEST_F(LastStateRecorderTest, AFailedWriteIsLoggedAndReportedByTheWaitAndALaterOneThatSucceedsIsNot) {
    const std::string missing = directory_ + "/not_there_yet";
    path_ = missing + "/sequencer_primary.last_state";
    LastStateRecorder<Phase> recorder(logger_, LastStateFile(path_, trading_day), "TestLastState");
    recorder.record(Phase::Open);
    EXPECT_THROW(recorder.wait_until_written(), PubSubItcException);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (errors_logged() == 0 && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    EXPECT_EQ(errors_logged(), 1);
    std::filesystem::create_directory(missing);
    recorder.record(Phase::Closed);
    EXPECT_NO_THROW(recorder.wait_until_written());
    EXPECT_EQ(phase_in_the_file(), "Closed");
}

TEST_F(LastStateRecorderTest, APhaseRecordedJustBeforeTheRecorderIsDestroyedIsWritten) {
    {
        LastStateRecorder<Phase> recorder(logger_, LastStateFile(path_, trading_day), "TestLastState");
        recorder.record(Phase::Closed);
    }
    EXPECT_EQ(phase_in_the_file(), "Closed");
}

TEST_F(LastStateRecorderTest, ARecorderWhoseWriteIsStuckIsDestroyedWithinAboutASecond) {
    make_the_next_write_wait();
    const auto before = std::chrono::steady_clock::now();
    {
        LastStateRecorder<Phase> recorder(logger_, LastStateFile(path_, trading_day), "TestLastState");
        recorder.record(Phase::Open);
        std::this_thread::sleep_for(std::chrono::milliseconds{200});
    }
    EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds{3000});
    let_the_write_go_on();
}

} // namespaces
