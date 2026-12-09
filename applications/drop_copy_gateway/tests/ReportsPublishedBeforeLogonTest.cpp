// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <gtest/gtest.h>

#include "ReportsPublishedBeforeLogon.hpp"

namespace drop_copy_gateway {

TEST(ReportsPublishedBeforeLogonTest, ReportsUpToTheNewestAtSubscriptionAreMarkedAndLaterOnesAreNot) {
    ReportsPublishedBeforeLogon reports;
    reports.start();
    // The publisher accepts the subscription when its newest record is 120.
    reports.note_subscribed(120);
    EXPECT_TRUE(reports.published_before_logon(100));
    EXPECT_TRUE(reports.published_before_logon(120));
    EXPECT_FALSE(reports.published_before_logon(121));
    EXPECT_FALSE(reports.published_before_logon(130));
}

TEST(ReportsPublishedBeforeLogonTest, EveryReportIsMarkedUntilTheSubscriptionIsAccepted) {
    ReportsPublishedBeforeLogon reports;
    reports.start();
    EXPECT_TRUE(reports.published_before_logon(1));
    EXPECT_TRUE(reports.published_before_logon(1'000'000));
}

TEST(ReportsPublishedBeforeLogonTest, WhenNothingWasPublishedBeforeTheLogonNothingIsMarked) {
    // A client that logs on before the first report of its scope: the publisher's newest record is older than that
    // report, so the report and every one after it are sent unmarked.
    ReportsPublishedBeforeLogon reports;
    reports.start();
    reports.note_subscribed(7);
    EXPECT_FALSE(reports.published_before_logon(8));
    EXPECT_FALSE(reports.published_before_logon(9));
}

TEST(ReportsPublishedBeforeLogonTest, ALaterAcceptanceWhileLoggedOnDoesNotMoveTheBoundary) {
    // The publishers change leader while the session stays logged on, and the new leader accepts the subscription
    // again, by then holding newer records; those were published after the logon and stay unmarked.
    ReportsPublishedBeforeLogon reports;
    reports.start();
    reports.note_subscribed(50);
    reports.note_subscribed(80);
    EXPECT_TRUE(reports.published_before_logon(50));
    EXPECT_FALSE(reports.published_before_logon(51));
    EXPECT_FALSE(reports.published_before_logon(80));
}

TEST(ReportsPublishedBeforeLogonTest, EachLogonSetsTheBoundaryAfresh) {
    ReportsPublishedBeforeLogon reports;
    reports.start();
    reports.note_subscribed(20);
    EXPECT_FALSE(reports.published_before_logon(25));
    // The session logs on again, to either instance, when the newest record is 50.
    reports.start();
    EXPECT_TRUE(reports.published_before_logon(25));
    reports.note_subscribed(50);
    EXPECT_TRUE(reports.published_before_logon(25));
    EXPECT_TRUE(reports.published_before_logon(50));
    EXPECT_FALSE(reports.published_before_logon(51));
}

} // namespaces
