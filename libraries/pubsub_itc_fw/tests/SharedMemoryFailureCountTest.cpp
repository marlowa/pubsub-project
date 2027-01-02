// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/HighResolutionClock.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/SharedMemoryFailure.hpp>
#include <pubsub_itc_fw/SharedMemoryFailureCount.hpp>

namespace pubsub_itc_fw::tests {

class SharedMemoryFailureCountTest : public ::testing::Test {
  protected:
    void SetUp() override {
        failures_.other_program_is(7);
    }

    HighResolutionClock::time_point start_{std::chrono::hours{1}};
    SharedMemoryFailureCount failures_{3, std::chrono::minutes{10}};
};

TEST_F(SharedMemoryFailureCountTest, ThreeFailuresWithinTheTimeGiveItUpAndEachIsNamed) {
    failures_.count(SharedMemoryFailure::WrongCheckValue, start_);
    failures_.count(SharedMemoryFailure::MessageNotCompleted, start_ + std::chrono::minutes{4});
    EXPECT_FALSE(failures_.given_up());
    failures_.count(SharedMemoryFailure::FoundByTheOther, start_ + std::chrono::minutes{10});
    EXPECT_TRUE(failures_.given_up());
    EXPECT_EQ(failures_.description(), "a message with the wrong check value; a message not completed in time; a failure found by the other program");
}

TEST_F(SharedMemoryFailureCountTest, AFailureLongerAgoThanTheTimeDoesNotCount) {
    failures_.count(SharedMemoryFailure::WrongCheckValue, start_);
    failures_.count(SharedMemoryFailure::ImpossibleValue, start_ + std::chrono::minutes{4});
    failures_.count(SharedMemoryFailure::ImpossibleValue, start_ + std::chrono::minutes{11});
    EXPECT_FALSE(failures_.given_up());
    failures_.count(SharedMemoryFailure::ImpossibleValue, start_ + std::chrono::minutes{12});
    EXPECT_TRUE(failures_.given_up());
}

TEST_F(SharedMemoryFailureCountTest, ItStaysGivenUpWhileTheOtherProgramIsTheSameRun) {
    for (int failure = 0; failure < 3; ++failure) {
        failures_.count(SharedMemoryFailure::WrongCheckValue, start_);
    }
    failures_.other_program_is(7);
    EXPECT_TRUE(failures_.given_up());
    failures_.count(SharedMemoryFailure::ImpossibleValue, start_ + std::chrono::hours{5});
    EXPECT_TRUE(failures_.given_up());
    EXPECT_EQ(failures_.description(), "a message with the wrong check value; a message with the wrong check value; a message with the wrong check value");
}

TEST_F(SharedMemoryFailureCountTest, TheCountBeginsAgainWhenTheOtherProgramHasBeenStartedAgain) {
    for (int failure = 0; failure < 3; ++failure) {
        failures_.count(SharedMemoryFailure::WrongCheckValue, start_);
    }
    failures_.other_program_is(8);
    EXPECT_FALSE(failures_.given_up());
    EXPECT_EQ(failures_.description(), "");
}

TEST_F(SharedMemoryFailureCountTest, ALimitOfNoneIsRefused) {
    EXPECT_THROW((SharedMemoryFailureCount{0, std::chrono::minutes{10}}), PreconditionAssertion);
}

} // namespaces
