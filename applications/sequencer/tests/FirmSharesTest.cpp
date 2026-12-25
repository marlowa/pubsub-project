// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include <gtest/gtest.h>

#include <leader_follower.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

#include "FirmShares.hpp"

namespace sequencer::tests {

namespace {

// Two firms as db/export_credentials.py writes them: CAM with a share of 8 and two comp ids, BNPP with the default.
constexpr const char* two_firms = R"(
[[firm]]
firm_id = "CAM"
most_new_orders_in_a_day = 8

[[firm]]
firm_id = "BNPP"

[[comp_id]]
comp_id = "CAM001"
firm_id = "CAM"

[[comp_id]]
comp_id = "CAM002"
firm_id = "CAM"

[[comp_id]]
comp_id = "BNPP078"
firm_id = "BNPP"
)";

class FirmSharesTest : public ::testing::Test {
  protected:
    void SetUp() override {
        directory_ = pubsub_itc_fw::tests_common::make_scratch_directory("firm_shares_test");
    }

    void TearDown() override {
        pubsub_itc_fw::tests_common::remove_scratch_directory(directory_);
    }

    std::string file_holding(const std::string& content) {
        const std::string path = directory_ + "/firm_shares.toml";
        std::ofstream(path) << content;
        return path;
    }

    std::vector<std::string> log_;
    pubsub_itc_fw::QuillLogger logger_{pubsub_itc_fw::FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); }};
    std::string directory_;
};

} // namespaces

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5.
TEST_F(FirmSharesTest, AFirmWithoutAShareOfItsOwnHasTheDefault) {
    FirmShares shares(100, logger_);
    const auto [ok, error] = shares.load(file_holding(two_firms));
    ASSERT_TRUE(ok) << error;
    EXPECT_EQ(shares.firm_count(), 2U);
    EXPECT_EQ(shares.total_of_shares(), 8 + 100);
}

// A firm's comp ids share one count, so that a firm gains nothing by using many comp ids.
TEST_F(FirmSharesTest, AFirmsCompIdsShareOneCountAndTheFirmIsAtItsShareOnceItIsReached) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    for (int order = 0; order < 4; ++order) {
        static_cast<void>(shares.note_new_order("CAM001"));
        static_cast<void>(shares.note_new_order("CAM002"));
    }
    EXPECT_TRUE(shares.at_share("CAM001"));
    EXPECT_TRUE(shares.at_share("CAM002"));
    EXPECT_FALSE(shares.at_share("BNPP078")) << "another firm trades on";
}

// Each point is said once, by the order that reaches it: with a share of 8, the sixth order is three quarters, the
// eighth both nine tenths (7.2 rounded up) and the share.
TEST_F(FirmSharesTest, EachPointOfAShareIsReportedOnceByTheOrderThatReachesIt) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    std::vector<int> three_quarters;
    std::vector<int> nine_tenths;
    std::vector<int> share;
    for (int order = 1; order <= 10; ++order) {
        const FirmShares::Noted noted = shares.note_new_order("CAM001");
        EXPECT_EQ(noted.firm_id, "CAM");
        EXPECT_EQ(noted.placed, order);
        EXPECT_EQ(noted.share, 8);
        if (noted.reached_three_quarters) {
            three_quarters.push_back(order);
        }
        if (noted.reached_nine_tenths) {
            nine_tenths.push_back(order);
        }
        if (noted.reached_share) {
            share.push_back(order);
        }
    }
    EXPECT_EQ(three_quarters, std::vector<int>{6});
    EXPECT_EQ(nine_tenths, std::vector<int>{8});
    EXPECT_EQ(share, std::vector<int>{8});
}

// A comp id the file does not name counts as a firm of its own, with the default share, said once at Warning, and is not
// part of the shares checked at start.
TEST_F(FirmSharesTest, ACompIdTheFileDoesNotNameIsAFirmOfItsOwnWithTheDefaultShare) {
    FirmShares shares(2, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    const int64_t total_before = shares.total_of_shares();
    EXPECT_FALSE(shares.at_share("STRANGER"));
    const FirmShares::Noted first = shares.note_new_order("STRANGER");
    EXPECT_EQ(first.firm_id, "STRANGER");
    EXPECT_EQ(first.share, 2);
    static_cast<void>(shares.note_new_order("STRANGER"));
    EXPECT_TRUE(shares.at_share("STRANGER"));
    EXPECT_EQ(shares.total_of_shares(), total_before);
    logger_.flush();
    int warnings = 0;
    for (const std::string& line : log_) {
        if (line.find("STRANGER is not named in the file of firms' shares") != std::string::npos) {
            ++warnings;
        }
    }
    EXPECT_EQ(warnings, 1);
}

TEST_F(FirmSharesTest, AFileThatCannotBeReadIsRefusedWithItsReason) {
    FirmShares shares(100, logger_);
    const auto [ok, error] = shares.load(directory_ + "/no_such_file.toml");
    EXPECT_FALSE(ok);
    EXPECT_NE(error.find("no_such_file.toml"), std::string::npos);
}

TEST_F(FirmSharesTest, AShareThatIsNotPositiveIsRefused) {
    FirmShares shares(100, logger_);
    EXPECT_FALSE(std::get<0>(shares.load(file_holding("[[firm]]\nfirm_id = \"CAM\"\nmost_new_orders_in_a_day = 0\n"))));
}

TEST_F(FirmSharesTest, ACompIdOfAFirmTheFileDoesNotNameIsRefused) {
    FirmShares shares(100, logger_);
    EXPECT_FALSE(std::get<0>(shares.load(file_holding("[[comp_id]]\ncomp_id = \"CAM001\"\nfirm_id = \"CAM\"\n"))));
}

TEST_F(FirmSharesTest, AFirmNamedTwiceIsRefused) {
    FirmShares shares(100, logger_);
    EXPECT_FALSE(std::get<0>(shares.load(file_holding("[[firm]]\nfirm_id = \"CAM\"\n\n[[firm]]\nfirm_id = \"CAM\"\n"))));
}

namespace {

// A FirmSharesForTheDay record, decoded, built from its lists; the vectors must outlive it.
pubsub_itc_fw_app::FirmSharesForTheDayView record_of(std::vector<pubsub_itc_fw_app::FirmShareEntryView>& firms,
                                                     std::vector<pubsub_itc_fw_app::CompIdFirmEntryView>& comp_ids) {
    pubsub_itc_fw_app::FirmSharesForTheDayView record{};
    record.trading_day = 20'261'128;
    record.firms = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::FirmShareEntryView>{firms.data(), firms.size()};
    record.comp_ids = pubsub_itc_fw_app::ListView<pubsub_itc_fw_app::CompIdFirmEntryView>{comp_ids.data(), comp_ids.size()};
    return record;
}

} // namespaces

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5: the WAL's shares for the day are applied in
// place of the file's, so that an edit made since in the database waits for the next day.
TEST_F(FirmSharesTest, TheDaysRecordReplacesTheFilesSharesAndKeepsEachFirmsCount) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    for (int order = 0; order < 3; ++order) {
        static_cast<void>(shares.note_new_order("CAM001"));
    }
    std::vector<pubsub_itc_fw_app::FirmShareEntryView> firms{{"CAM", 4}, {"BNPP", 100}};
    std::vector<pubsub_itc_fw_app::CompIdFirmEntryView> comp_ids{{"CAM001", "CAM"}, {"CAM002", "CAM"}, {"BNPP078", "BNPP"}};
    shares.take_from_wal(record_of(firms, comp_ids));
    EXPECT_FALSE(shares.at_share("CAM002")) << "three placed of the record's share of four";
    const FirmShares::Noted fourth = shares.note_new_order("CAM002");
    EXPECT_EQ(fourth.placed, 4);
    EXPECT_EQ(fourth.share, 4);
    EXPECT_TRUE(fourth.reached_share);
    EXPECT_TRUE(shares.at_share("CAM001"));
}

TEST_F(FirmSharesTest, ACompIdThatCountedOnItsOwnJoinsItsFirmsCountWhenTheRecordNamesIt) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    static_cast<void>(shares.note_new_order("CAM003"));
    static_cast<void>(shares.note_new_order("CAM003"));
    std::vector<pubsub_itc_fw_app::FirmShareEntryView> firms{{"CAM", 8}, {"BNPP", 100}};
    std::vector<pubsub_itc_fw_app::CompIdFirmEntryView> comp_ids{{"CAM001", "CAM"}, {"CAM003", "CAM"}};
    shares.take_from_wal(record_of(firms, comp_ids));
    EXPECT_EQ(shares.note_new_order("CAM001").placed, 3) << "CAM003's two orders now count with CAM";
}

TEST_F(FirmSharesTest, TheRecordFilledFromTheFileGivesBackTheSameShares) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    std::vector<pubsub_itc_fw_app::FirmShareEntry> firms;
    std::vector<pubsub_itc_fw_app::CompIdFirmEntry> comp_ids;
    shares.fill_record(firms, comp_ids);
    ASSERT_EQ(firms.size(), 2U);
    EXPECT_EQ(comp_ids.size(), 3U);
    std::vector<pubsub_itc_fw_app::FirmShareEntryView> firm_views;
    firm_views.reserve(firms.size());
    for (const auto& firm : firms) {
        firm_views.push_back({firm.firm_id, firm.share});
    }
    std::vector<pubsub_itc_fw_app::CompIdFirmEntryView> comp_id_views;
    comp_id_views.reserve(comp_ids.size());
    for (const auto& entry : comp_ids) {
        comp_id_views.push_back({entry.comp_id, entry.firm_id});
    }
    FirmShares copy(100, logger_);
    copy.take_from_wal(record_of(firm_views, comp_id_views));
    EXPECT_EQ(copy.total_of_shares(), shares.total_of_shares());
    EXPECT_EQ(copy.firm_count(), 2U);
    for (int order = 0; order < 8; ++order) {
        static_cast<void>(copy.note_new_order("CAM002"));
    }
    EXPECT_TRUE(copy.at_share("CAM001")) << "CAM002 and CAM001 are one firm, CAM, with a share of eight";
}

// docs/availability/the_record_of_commands_never_stops_trading.md, section 5.1: a share changed for the day keeps what the
// firm has placed, and a share lowered below it refuses the firm's further new orders.
TEST_F(FirmSharesTest, AShareChangedForTheDayKeepsWhatTheFirmHasPlaced) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    for (int order = 0; order < 5; ++order) {
        static_cast<void>(shares.note_new_order("CAM001"));
    }
    EXPECT_EQ(shares.share_of("CAM"), std::optional<int64_t>{8});
    EXPECT_TRUE(shares.change_share("CAM", 4));
    EXPECT_EQ(shares.share_of("CAM"), std::optional<int64_t>{4});
    EXPECT_TRUE(shares.at_share("CAM002")) << "five placed, above the new share of four";
    EXPECT_TRUE(shares.change_share("CAM", 20));
    EXPECT_FALSE(shares.at_share("CAM002"));
    EXPECT_EQ(shares.total_of_shares(), 20 + 100);
}

TEST_F(FirmSharesTest, AFirmTheSharesDoNotNameHasNoShareToChange) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    static_cast<void>(shares.note_new_order("STRANGER"));
    EXPECT_FALSE(shares.share_of("STRANGER").has_value()) << "a comp id counted as a firm of its own is not a firm whose share an operator changes";
    EXPECT_FALSE(shares.change_share("STRANGER", 5));
    EXPECT_FALSE(shares.change_share("NOBODY", 5));
}

TEST_F(FirmSharesTest, TheLargestFirmsAreNamedMostFirst) {
    FirmShares shares(100, logger_);
    ASSERT_TRUE(std::get<0>(shares.load(file_holding(two_firms))));
    for (int order = 0; order < 3; ++order) {
        static_cast<void>(shares.note_new_order("CAM001"));
    }
    static_cast<void>(shares.note_new_order("STRANGER"));
    EXPECT_EQ(shares.largest_firms(2), "CAM 3, STRANGER 1");
    EXPECT_EQ(shares.largest_firms(10).substr(0, 9), "CAM 3, ST");
}

} // namespaces
