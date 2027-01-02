// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <filesystem>
#include <fstream>
#include <string>

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/FileDescriptor.hpp>
#include <pubsub_itc_fw/UnixSocketFile.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

namespace pubsub_itc_fw::tests {

class UnixSocketFileTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = tests_common::make_scratch_directory("socket");
        std::filesystem::permissions(directory_, std::filesystem::perms::owner_all);
        path_ = (directory_ / "engine.socket").string();
    }
    void TearDown() override {
        tests_common::remove_scratch_directory(directory_.string());
    }

    void expect_refused(const std::string& path, const std::string& reason) const {
        const auto [listening, listen_reason] = UnixSocketFile::listen(path);
        EXPECT_EQ(listening, nullptr);
        EXPECT_NE(listen_reason.find(reason), std::string::npos) << listen_reason;
    }

    // Leaves the file as a program does that is killed.
    void leave_file_behind() const {
        const int child = fork();
        ASSERT_NE(child, -1);
        if (child == 0) {
            const auto [listening, reason] = UnixSocketFile::listen(path_);
            _exit(listening == nullptr ? 1 : 0);
        }
        int status = -1;
        ASSERT_EQ(waitpid(child, &status, 0), child);
        ASSERT_EQ(status, 0);
        ASSERT_TRUE(std::filesystem::exists(path_));
    }

    std::filesystem::path directory_;
    std::string path_;
};

TEST_F(UnixSocketFileTest, TwoProgramsAreJoinedAndTheFileIsRemovedAtTheEnd) {
    {
        const auto [listening, listen_reason] = UnixSocketFile::listen(path_);
        ASSERT_NE(listening, nullptr) << listen_reason;
        const auto [nobody, nobody_reason] = listening->accept();
        EXPECT_FALSE(nobody.is_open());
        EXPECT_EQ(nobody_reason, "");

        const auto [ours, connect_reason] = UnixSocketFile::connect(path_);
        ASSERT_TRUE(ours.is_open()) << connect_reason;
        const auto [theirs, accept_reason] = listening->accept();
        ASSERT_TRUE(theirs.is_open()) << accept_reason;

        std::array<char, 8> read{};
        EXPECT_EQ(recv(theirs.get(), read.data(), read.size(), 0), -1) << "a socket that waits";
        ASSERT_EQ(send(ours.get(), "hello", 5, MSG_NOSIGNAL), 5);
        ASSERT_EQ(recv(theirs.get(), read.data(), read.size(), 0), 5);
        EXPECT_STREQ(read.data(), "hello");
    }
    EXPECT_FALSE(std::filesystem::exists(path_));
}

TEST_F(UnixSocketFileTest, TheFileOfAProgramThatWasKilledIsReplaced) {
    leave_file_behind();
    const auto [nobody, connect_reason] = UnixSocketFile::connect(path_);
    EXPECT_FALSE(nobody.is_open());
    EXPECT_NE(connect_reason.find("Connection refused"), std::string::npos) << connect_reason;

    const auto [listening, reason] = UnixSocketFile::listen(path_);
    ASSERT_NE(listening, nullptr) << reason;
    EXPECT_TRUE(std::get<0>(UnixSocketFile::connect(path_)).is_open());
}

TEST_F(UnixSocketFileTest, TheFileOfAProgramThatIsRunningIsLeftAlone) {
    const auto [listening, reason] = UnixSocketFile::listen(path_);
    ASSERT_NE(listening, nullptr) << reason;
    expect_refused(path_, "another program is listening");
    EXPECT_TRUE(std::get<0>(UnixSocketFile::connect(path_)).is_open());
}

TEST_F(UnixSocketFileTest, AProgramTooBusyToTakeConnectionsStillHasItsPlace) {
    const auto [listening, reason] = UnixSocketFile::listen(path_);
    ASSERT_NE(listening, nullptr) << reason;
    std::array<FileDescriptor, 64> waiting;
    bool refused = false;
    for (FileDescriptor& one : waiting) {
        one = std::get<0>(UnixSocketFile::connect(path_));
        refused = refused || !one.is_open();
    }
    ASSERT_TRUE(refused) << "there was always room for one more, so this shows nothing";
    expect_refused(path_, "another program is listening");
}

TEST_F(UnixSocketFileTest, AFileThatAnotherProgramHasMadeSinceIsNotRemoved) {
    {
        const auto [listening, reason] = UnixSocketFile::listen(path_);
        ASSERT_NE(listening, nullptr) << reason;
        std::filesystem::rename(path_, path_ + ".moved");
        const std::ofstream other(path_);
    }
    EXPECT_TRUE(std::filesystem::exists(path_));
}

TEST_F(UnixSocketFileTest, TheDirectoryMayHaveALongerPathThanASocketCan) {
    const std::filesystem::path longer = directory_ / std::string(150, 'x');
    std::filesystem::create_directory(longer);
    std::filesystem::permissions(longer, std::filesystem::perms::owner_all);
    const std::string path = (longer / "engine.socket").string();
    {
        const auto [listening, reason] = UnixSocketFile::listen(path);
        ASSERT_NE(listening, nullptr) << reason;
        EXPECT_TRUE(std::filesystem::exists(path));
        EXPECT_TRUE(std::get<0>(UnixSocketFile::connect(path)).is_open());
    }
    EXPECT_FALSE(std::filesystem::exists(path));
}

TEST_F(UnixSocketFileTest, SomethingOtherThanASocketIsLeftAlone) {
    { const std::ofstream other(path_); }
    expect_refused(path_, "something other than a socket");
    EXPECT_TRUE(std::filesystem::exists(path_));
}

TEST_F(UnixSocketFileTest, ADirectoryThatAnyUserCanReachIsRefusedByBothPrograms) {
    const auto [listening, reason] = UnixSocketFile::listen(path_);
    ASSERT_NE(listening, nullptr) << reason;
    for (const std::filesystem::perms allowed :
         {std::filesystem::perms::others_read, std::filesystem::perms::others_write, std::filesystem::perms::others_exec}) {
        std::filesystem::permissions(directory_, std::filesystem::perms::owner_all | allowed);
        expect_refused((directory_ / "other.socket").string(), "any user of the machine can reach");
        const auto [connected, connect_reason] = UnixSocketFile::connect(path_);
        EXPECT_FALSE(connected.is_open());
        EXPECT_NE(connect_reason.find("any user of the machine can reach"), std::string::npos) << connect_reason;
    }
}

TEST_F(UnixSocketFileTest, APathThatCannotBeUsedIsRefusedWithTheReason) {
    expect_refused((directory_ / std::string(100, 'x')).string(), "too long for the file of a socket");
    expect_refused("engine.socket", "is not that of a file, beginning at the root directory");
    expect_refused("", "is not that of a file, beginning at the root directory");
    expect_refused("/", "is not that of a file, beginning at the root directory");
    expect_refused((directory_ / "missing" / "engine.socket").string(), "cannot be opened");
}

} // namespaces
