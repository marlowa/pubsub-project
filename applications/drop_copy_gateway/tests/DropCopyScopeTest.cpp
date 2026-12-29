// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdio>
#include <fstream>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

#include "DropCopyConfiguration.hpp"
#include "DropCopyScope.hpp"

namespace drop_copy_gateway {

namespace {

DropCopySessionConfiguration session(const std::string& comp_id, std::vector<std::string> firms, std::vector<std::string> comp_ids) {
    DropCopySessionConfiguration configuration;
    configuration.comp_id = comp_id;
    configuration.firms = std::move(firms);
    configuration.comp_ids = std::move(comp_ids);
    return configuration;
}

const std::unordered_map<std::string, std::string> firms_of_venue = {
    {"MEMBER1", "FIRM_A"},
    {"MEMBER2", "FIRM_A"},
    {"MEMBER3", "FIRM_B"},
};

} // namespaces

// A session that names a firm receives every comp id of that firm and no other.
TEST(DropCopyScopeTest, ASessionNamingAFirmReceivesEveryCompIdOfThatFirm) {
    const DropCopyScope scope({session("DC1", {"FIRM_A"}, {})}, firms_of_venue);
    EXPECT_TRUE(scope.receives(0, "MEMBER1"));
    EXPECT_TRUE(scope.receives(0, "MEMBER2"));
    EXPECT_FALSE(scope.receives(0, "MEMBER3"));
    EXPECT_EQ(scope.comp_id_count(0), 2U);
}

// A session that names a comp id receives it whatever its firm, and whether or not the firm file names it.
TEST(DropCopyScopeTest, ASessionNamingACompIdReceivesItWhateverItsFirm) {
    const DropCopyScope scope({session("DC1", {}, {"MEMBER3", "UNLISTED"})}, firms_of_venue);
    EXPECT_TRUE(scope.receives(0, "MEMBER3"));
    EXPECT_TRUE(scope.receives(0, "UNLISTED"));
    EXPECT_FALSE(scope.receives(0, "MEMBER1"));
}

// Each session's scope is its own.
TEST(DropCopyScopeTest, EachSessionHasItsOwnScope) {
    const DropCopyScope scope({session("DC1", {"FIRM_A"}, {}), session("DC2", {"FIRM_B"}, {"MEMBER1"})}, firms_of_venue);
    EXPECT_FALSE(scope.receives(0, "MEMBER3"));
    EXPECT_TRUE(scope.receives(1, "MEMBER3"));
    EXPECT_TRUE(scope.receives(1, "MEMBER1"));
    EXPECT_FALSE(scope.receives(1, "MEMBER2"));
}

// The firm file is read from its [[comp_id]] entries; the [[firm]] entries the sequencer reads are passed over.
TEST(DropCopyScopeTest, TheFirmFileIsReadFromItsCompIdEntries) {
    const std::string directory = pubsub_itc_fw::tests_common::make_scratch_directory("drop_copy_scope");
    const std::string path = directory + "/firms.toml";
    {
        std::ofstream file(path);
        file << "[[firm]]\nfirm_id = \"FIRM_A\"\nmost_new_orders_in_a_day = 100\n\n"
                "[[comp_id]]\ncomp_id = \"MEMBER1\"\nfirm_id = \"FIRM_A\"\n\n"
                "[[comp_id]]\ncomp_id = \"MEMBER3\"\nfirm_id = \"FIRM_B\"\n";
    }
    std::unordered_map<std::string, std::string> firm_of_comp_id;
    const auto [read, error] = DropCopyScope::read_firm_file(path, firm_of_comp_id);
    pubsub_itc_fw::tests_common::remove_scratch_directory(directory);
    ASSERT_TRUE(read) << error;
    EXPECT_EQ(firm_of_comp_id.size(), 2U);
    EXPECT_EQ(firm_of_comp_id.at("MEMBER1"), "FIRM_A");
    EXPECT_EQ(firm_of_comp_id.at("MEMBER3"), "FIRM_B");
}

// A comp id entry with no firm is refused, rather than taken to belong to no firm.
TEST(DropCopyScopeTest, ACompIdEntryWithNoFirmIsRefused) {
    const std::string directory = pubsub_itc_fw::tests_common::make_scratch_directory("drop_copy_scope");
    const std::string path = directory + "/firms.toml";
    {
        std::ofstream file(path);
        file << "[[comp_id]]\ncomp_id = \"MEMBER1\"\n";
    }
    std::unordered_map<std::string, std::string> firm_of_comp_id;
    const auto [read, error] = DropCopyScope::read_firm_file(path, firm_of_comp_id);
    pubsub_itc_fw::tests_common::remove_scratch_directory(directory);
    EXPECT_FALSE(read);
}

} // namespaces
