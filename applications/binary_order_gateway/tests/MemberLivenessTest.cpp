// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include <cstdint>
#include <limits>

#include "MemberLiveness.hpp"

namespace {

using binary_order_gateway::MemberLiveness;
using Action = MemberLiveness::Action;

TEST(MemberLivenessTest, AHeartbeatIsDueOnceInEachIntervalInWhichNothingWasSent) {
    MemberLiveness member;
    member.logged_on(3);
    for (int beat = 0; beat < 4; ++beat) {
        member.received();
        EXPECT_EQ(member.on_second(), Action::None);
        EXPECT_EQ(member.on_second(), Action::None);
        EXPECT_EQ(member.on_second(), Action::SendHeartbeat);
    }
}

TEST(MemberLivenessTest, AnythingSentPutsTheHeartbeatOff) {
    MemberLiveness member;
    member.logged_on(3);
    EXPECT_EQ(member.on_second(), Action::None);
    EXPECT_EQ(member.on_second(), Action::None);
    member.sent();
    member.received();
    EXPECT_EQ(member.on_second(), Action::None);
    EXPECT_EQ(member.on_second(), Action::None);
    EXPECT_EQ(member.on_second(), Action::SendHeartbeat);
}

TEST(MemberLivenessTest, ASilentMembersSessionEndsAfterMoreThanTwiceTheInterval) {
    MemberLiveness member;
    member.logged_on(3);
    for (int second = 1; second <= 6; ++second) {
        EXPECT_NE(member.on_second(), Action::EndSession) << "second " << second;
    }
    EXPECT_EQ(member.on_second(), Action::EndSession);
    EXPECT_EQ(member.seconds_since_received(), 7);
}

TEST(MemberLivenessTest, AMemberThatSendsOnceInEachIntervalIsNeverSilent) {
    // The shortest interval, and each message a second late.
    MemberLiveness member;
    member.logged_on(1);
    for (int beat = 0; beat < 10; ++beat) {
        EXPECT_NE(member.on_second(), Action::EndSession);
        EXPECT_NE(member.on_second(), Action::EndSession);
        member.received();
    }
}

TEST(MemberLivenessTest, TheLongestIntervalIsNotTakenForSilence) {
    MemberLiveness member;
    member.logged_on(std::numeric_limits<int32_t>::max());
    EXPECT_EQ(member.on_second(), Action::None);
}

} // namespaces
