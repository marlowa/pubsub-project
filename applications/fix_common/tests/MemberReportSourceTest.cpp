// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "MemberReportSource.hpp"

namespace fix_common {

namespace {
constexpr int old_leader = 31;
constexpr int new_leader = 32;
} // un-named namespace

TEST(MemberReportSourceTest, NothingIsPassedOnUntilTheLeaderStartsAndAllOfItOnceTheMemberHasCaughtUp) {
    MemberReportSource source;
    EXPECT_FALSE(source.passes_on(old_leader)) << "the logon is not settled";
    source.asked(1);
    EXPECT_FALSE(source.passes_on(old_leader));
    EXPECT_TRUE(source.started(1, old_leader));
    EXPECT_TRUE(source.passes_on(old_leader));
    EXPECT_TRUE(source.behind());
    EXPECT_TRUE(source.completed(1, old_leader));
    EXPECT_FALSE(source.behind());
    EXPECT_TRUE(source.passes_on(old_leader));
    EXPECT_TRUE(source.passes_on(new_leader)) << "live reports are passed on whichever instance leads";
}

// A new leader sends live reports before the gateway has asked it to carry on: they are newer than those still missing.
TEST(MemberReportSourceTest, ANewLeadersLiveReportsAreNotPassedOnAheadOfThoseStillMissing) {
    MemberReportSource source;
    source.asked(1);
    EXPECT_TRUE(source.started(1, old_leader));
    EXPECT_FALSE(source.passes_on(new_leader));
    source.asked(2);
    EXPECT_FALSE(source.passes_on(new_leader));
    EXPECT_TRUE(source.started(2, new_leader));
    EXPECT_TRUE(source.passes_on(new_leader));
    EXPECT_FALSE(source.passes_on(old_leader));
}

TEST(MemberReportSourceTest, TheAnswerToAnEarlierRequestIsIgnored) {
    MemberReportSource source;
    source.asked(1);
    EXPECT_TRUE(source.started(1, old_leader));
    source.asked(2);
    EXPECT_FALSE(source.passes_on(old_leader)) << "still arriving for the first request, and sent again for the second";
    EXPECT_FALSE(source.started(1, old_leader));
    EXPECT_FALSE(source.completed(1, old_leader));
    EXPECT_TRUE(source.started(2, old_leader));
    EXPECT_FALSE(source.completed(1, old_leader));
    EXPECT_FALSE(source.completed(2, new_leader));
    EXPECT_TRUE(source.behind());
}

// Whatever the leader sends or says meanwhile, the member is sent nothing until its gateway asks.
TEST(MemberReportSourceTest, AMemberThatFellBehindIsPassedNothingUntilItsGatewayAsksAgain) {
    MemberReportSource source;
    source.asked(1);
    EXPECT_TRUE(source.started(1, old_leader));
    source.fell_behind();
    EXPECT_TRUE(source.has_fallen_behind());
    EXPECT_FALSE(source.behind()) << "its reports would be asked for while its connection is full";
    EXPECT_FALSE(source.passes_on(old_leader));
    EXPECT_FALSE(source.completed(1, old_leader)) << "the end of the earlier answer made its reports live";
    EXPECT_FALSE(source.started(1, old_leader));
    source.asked(2);
    EXPECT_FALSE(source.has_fallen_behind());
    EXPECT_TRUE(source.started(2, old_leader));
    EXPECT_TRUE(source.completed(2, old_leader));
    EXPECT_TRUE(source.passes_on(old_leader));
}

} // namespaces
