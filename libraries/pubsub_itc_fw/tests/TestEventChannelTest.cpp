// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>

#include <unistd.h>

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ConfigurationException.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/SlabHandle.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/TestEventsConfiguration.hpp>
#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include <tell_the_test/Messages.hpp>
#include <test_events.hpp>

namespace pubsub_itc_fw::tests {

namespace {

struct SentMessage {
    ConnectionID connection;
    int16_t pdu_id{0};
    std::vector<uint8_t> bytes;
};

class RecordingLinks : public TestEventLinksInterface {
  public:
    void send_test_event(const ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override {
        sent.push_back(SentMessage{connection, pdu_id, std::vector<uint8_t>(bytes, bytes + size)});
    }
    std::vector<SentMessage> sent;
};

template <typename View> View decoded(const SentMessage& message) {
    std::array<uint8_t, 256> arena_storage{};
    BumpAllocator arena(arena_storage.data(), arena_storage.size());
    View view{};
    size_t consumed = 0;
    size_t arena_needed = 0;
    EXPECT_TRUE(decode(view, message.bytes.data(), message.bytes.size(), consumed, arena, arena_needed));
    EXPECT_EQ(consumed, message.bytes.size());
    return view;
}

tell_the_test::Hello introduction(const SentMessage& message) {
    const std::optional<tell_the_test::Hello> hello = tell_the_test::read_hello(message.bytes.data(), message.bytes.size());
    EXPECT_TRUE(hello.has_value());
    return hello.value_or(tell_the_test::Hello{});
}

class TestEventChannelTest : public ::testing::Test {
  protected:
    RecordingLinks links_;
    TestEventChannel channel_{links_, "sequencer_primary", 1, "SequencerThread"};
    const ConnectionID to_test_{7, "test_events"};
    const ConnectionID elsewhere_{8, "peer"};

    EventMessage checkpoint_request(const ConnectionID& connection, int64_t number) {
        tell_the_test::FieldWriter writer(request_bytes_.data(), request_bytes_.size());
        writer.write_integer(number);
        return EventMessage::create_framework_pdu_message(request_bytes_.data(), static_cast<int>(writer.size()), invalid_slab_handle, connection,
                                                          tell_the_test::message_ids::checkpoint_request, 0);
    }

  private:
    std::array<uint8_t, 64> request_bytes_{};
};

} // un-named namespace

TEST_F(TestEventChannelTest, WithNoConnectionAnEventSendsNothing) {
    channel_.role_changed("sequencer", 1, LeadershipRole::Unknown, LeadershipRole::Leader, 1);
    EXPECT_FALSE(channel_.connected());
    EXPECT_TRUE(links_.sent.empty());
}

TEST_F(TestEventChannelTest, AConnectionToAnotherServiceIsNotClaimed) {
    EXPECT_FALSE(channel_.on_connection_established(elsewhere_));
    EXPECT_FALSE(channel_.connected());
    EXPECT_TRUE(links_.sent.empty());
}

TEST_F(TestEventChannelTest, TheConnectionToTheTestIsClaimedAndTheThreadIntroducesItself) {
    EXPECT_TRUE(channel_.on_connection_established(to_test_));
    EXPECT_TRUE(channel_.connected());
    ASSERT_EQ(links_.sent.size(), 1U);
    EXPECT_EQ(links_.sent[0].connection, to_test_);
    EXPECT_EQ(links_.sent[0].pdu_id, tell_the_test::message_ids::hello);
    const tell_the_test::Hello hello = introduction(links_.sent[0]);
    EXPECT_EQ(hello.component, "sequencer_primary");
    EXPECT_EQ(hello.instance, 1);
    EXPECT_EQ(hello.thread, "SequencerThread");
}

TEST_F(TestEventChannelTest, AChangeOfRoleIsSentWithEveryField) {
    channel_.on_connection_established(to_test_);
    channel_.role_changed("sequencer", 2, LeadershipRole::Follower, LeadershipRole::Leader, 14);
    ASSERT_EQ(links_.sent.size(), 2U);
    EXPECT_EQ(links_.sent[1].pdu_id, RoleChanged::message_pdu_id);
    const auto event = decoded<RoleChangedView>(links_.sent[1]);
    EXPECT_EQ(event.owner, "sequencer");
    EXPECT_EQ(event.instance, 2);
    EXPECT_EQ(event.from_role, LeadershipRole::Follower);
    EXPECT_EQ(event.to_role, LeadershipRole::Leader);
    EXPECT_EQ(event.epoch, 14);
}

TEST_F(TestEventChannelTest, TheIntroductionCarriesTheProcessId) {
    channel_.on_connection_established(to_test_);
    ASSERT_EQ(links_.sent.size(), 1U);
    EXPECT_EQ(introduction(links_.sent[0]).process_id, static_cast<int64_t>(getpid()));
}

TEST_F(TestEventChannelTest, AChangeOfLeaseIsSentWithEveryField) {
    channel_.on_connection_established(to_test_);
    channel_.lease_changed("SequencerThread", 2, LeaseChange::Granted, Voter::ThirdVoter, 9);
    ASSERT_EQ(links_.sent.size(), 2U);
    EXPECT_EQ(links_.sent[1].pdu_id, LeaseChanged::message_pdu_id);
    const auto event = decoded<LeaseChangedView>(links_.sent[1]);
    EXPECT_EQ(event.owner, "SequencerThread");
    EXPECT_EQ(event.instance, 2);
    EXPECT_EQ(event.change, LeaseChange::Granted);
    EXPECT_EQ(event.granted_by, Voter::ThirdVoter);
    EXPECT_EQ(event.epoch, 9);
}

TEST_F(TestEventChannelTest, AGrantByAThirdVoterIsSentWithEveryField) {
    channel_.on_connection_established(to_test_);
    channel_.lease_granted_to(4, 1, 17);
    ASSERT_EQ(links_.sent.size(), 2U);
    EXPECT_EQ(links_.sent[1].pdu_id, LeaseGrantedTo::message_pdu_id);
    const auto event = decoded<LeaseGrantedToView>(links_.sent[1]);
    EXPECT_EQ(event.pair_id, 4);
    EXPECT_EQ(event.instance, 1);
    EXPECT_EQ(event.epoch, 17);
}

TEST_F(TestEventChannelTest, ARefusalByAThirdVoterIsSentWithEveryField) {
    channel_.on_connection_established(to_test_);
    channel_.lease_refused_to(4, 2, 18, "restarting");
    ASSERT_EQ(links_.sent.size(), 2U);
    EXPECT_EQ(links_.sent[1].pdu_id, LeaseRefusedTo::message_pdu_id);
    const auto event = decoded<LeaseRefusedToView>(links_.sent[1]);
    EXPECT_EQ(event.pair_id, 4);
    EXPECT_EQ(event.instance, 2);
    EXPECT_EQ(event.epoch, 18);
    EXPECT_EQ(event.reason, "restarting");
}

TEST_F(TestEventChannelTest, AnotherConnectionMadeOrLostIsReportedWithTheReasonItWasLost) {
    channel_.on_connection_established(to_test_);
    EXPECT_FALSE(channel_.on_connection_lost(elsewhere_, "peer closed connection"));
    EXPECT_FALSE(channel_.on_connection_established(elsewhere_));
    ASSERT_EQ(links_.sent.size(), 3U);
    EXPECT_EQ(links_.sent[1].pdu_id, ConnectionChanged::message_pdu_id);
    const auto lost = decoded<ConnectionChangedView>(links_.sent[1]);
    EXPECT_EQ(lost.service, "peer");
    EXPECT_EQ(lost.connection, 8);
    EXPECT_FALSE(lost.made);
    EXPECT_EQ(lost.reason, "peer closed connection");
    const auto made = decoded<ConnectionChangedView>(links_.sent[2]);
    EXPECT_TRUE(made.made);
    EXPECT_EQ(made.reason, "");
}

TEST_F(TestEventChannelTest, ALostConnectionIsNamedByTheServiceItWasMadeFor) {
    channel_.on_connection_established(to_test_);
    channel_.on_connection_established(elsewhere_);
    // The framework names a lost connection by its id alone.
    EXPECT_FALSE(channel_.on_connection_lost(ConnectionID{8, ""}, "closed"));
    ASSERT_EQ(links_.sent.size(), 3U);
    const auto lost = decoded<ConnectionChangedView>(links_.sent[2]);
    EXPECT_EQ(lost.service, "peer");
    EXPECT_EQ(lost.connection, 8);
    EXPECT_FALSE(lost.made);
}

TEST_F(TestEventChannelTest, AConnectionMadeBeforeTheTestIsReportedWhenTheTestConnects) {
    EXPECT_FALSE(channel_.on_connection_established(elsewhere_));
    EXPECT_TRUE(links_.sent.empty());
    channel_.on_connection_established(to_test_);
    ASSERT_EQ(links_.sent.size(), 2U);
    EXPECT_EQ(links_.sent[0].pdu_id, tell_the_test::message_ids::hello);
    EXPECT_EQ(links_.sent[1].pdu_id, ConnectionChanged::message_pdu_id);
    const auto made = decoded<ConnectionChangedView>(links_.sent[1]);
    EXPECT_EQ(made.service, "peer");
    EXPECT_TRUE(made.made);
}

TEST_F(TestEventChannelTest, AConnectionMadeAndLostBeforeTheTestIsNotReported) {
    EXPECT_FALSE(channel_.on_connection_established(elsewhere_));
    EXPECT_FALSE(channel_.on_connection_lost(elsewhere_, "gone"));
    channel_.on_connection_established(to_test_);
    ASSERT_EQ(links_.sent.size(), 1U);
    EXPECT_EQ(links_.sent[0].pdu_id, tell_the_test::message_ids::hello);
}

TEST_F(TestEventChannelTest, ACheckpointRequestIsAnsweredWithItsNumber) {
    channel_.on_connection_established(to_test_);
    EXPECT_TRUE(channel_.on_framework_pdu_message(checkpoint_request(to_test_, 42)));
    ASSERT_EQ(links_.sent.size(), 2U);
    EXPECT_EQ(links_.sent[1].pdu_id, tell_the_test::message_ids::checkpoint_reached);
    EXPECT_EQ(tell_the_test::FieldReader(links_.sent[1].bytes.data(), links_.sent[1].bytes.size()).read_integer(), 42);
}

TEST_F(TestEventChannelTest, AMessageOnAnotherConnectionIsLeftToTheOwner) {
    channel_.on_connection_established(to_test_);
    EXPECT_FALSE(channel_.on_framework_pdu_message(checkpoint_request(elsewhere_, 1)));
    EXPECT_EQ(links_.sent.size(), 1U);
}

TEST_F(TestEventChannelTest, OnceTheConnectionIsLostNothingMoreIsSent) {
    channel_.on_connection_established(to_test_);
    EXPECT_FALSE(channel_.on_connection_lost(elsewhere_)); // reported, as another connection lost
    EXPECT_TRUE(channel_.on_connection_lost(to_test_));
    EXPECT_FALSE(channel_.connected());
    const size_t sent_while_connected = links_.sent.size();
    EXPECT_EQ(sent_while_connected, 2U);
    channel_.role_changed("sequencer", 1, LeadershipRole::Leader, LeadershipRole::Follower, 2);
    channel_.lease_changed("SequencerThread", 1, LeaseChange::RanOut, Voter::NoVoter, 2);
    channel_.lease_granted_to(1, 1, 2);
    channel_.lease_refused_to(1, 2, 3, "restarting");
    EXPECT_FALSE(channel_.on_connection_established(elsewhere_));
    EXPECT_FALSE(channel_.on_connection_lost(elsewhere_));
    EXPECT_FALSE(channel_.on_framework_pdu_message(checkpoint_request(to_test_, 3)));
    EXPECT_EQ(links_.sent.size(), sent_while_connected);
}

namespace {

TestEventsConfiguration loaded(std::string_view text) {
    TomlConfiguration toml;
    const auto [parsed, error] = toml.load_string(text);
    EXPECT_TRUE(parsed) << error;
    return TestEventsConfigurationLoader::load(toml);
}

} // un-named namespace

TEST(TestEventsConfigurationTest, WithNoSectionNoTestEventsAreSent) {
    EXPECT_FALSE(loaded("[reactor]\nx = 1\n").enabled);
}

TEST(TestEventsConfigurationTest, AFullSectionGivesTheListenerAndTheNameTheTestKnowsTheComponentBy) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine\"\n");
    EXPECT_TRUE(configuration.enabled);
    EXPECT_EQ(configuration.host, "127.0.0.1");
    EXPECT_EQ(configuration.port, 45'123);
    EXPECT_EQ(configuration.component, "matching_engine");
}

TEST(TestEventsConfigurationTest, ASectionWithoutTheComponentIsRefused) {
    EXPECT_THROW(loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\n"), ConfigurationException);
}

TEST(TestEventsConfigurationTest, WithoutTheListNoOrderIsReported) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine\"\n");
    EXPECT_TRUE(configuration.report_orders_of.empty());
    EXPECT_FALSE(configuration.reports_orders_of("INJECT-TEST"));
}

TEST(TestEventsConfigurationTest, OnlyTheListedCompIdsHaveTheirOrdersReported) {
    const auto configuration =
        loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine\"\nreport_orders_of = [\"INJECT-TEST\", \"CLIENT\"]\n");
    EXPECT_TRUE(configuration.reports_orders_of("INJECT-TEST"));
    EXPECT_TRUE(configuration.reports_orders_of("CLIENT"));
    EXPECT_FALSE(configuration.reports_orders_of("CLIENT2"));
    EXPECT_FALSE(configuration.reports_orders_of(""));
}

TEST(TestEventsConfigurationTest, AListThatIsNotOfStringsIsRefused) {
    EXPECT_THROW(loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"m\"\nreport_orders_of = \"INJECT-TEST\"\n"), ConfigurationException);
}

TEST(TestEventsConfigurationTest, WithoutTheirKeysNoCompIdIsExpectedToHaveNoSessionAndAnnouncementsAreNotDelayed) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"sequencer_primary\"\n");
    EXPECT_TRUE(configuration.comp_ids_without_session.empty());
    EXPECT_FALSE(configuration.expects_no_session_for("INJECT-TEST"));
    EXPECT_EQ(configuration.delay_session_announcements_ms, 0);
}

TEST(TestEventsConfigurationTest, OnlyTheListedCompIdsAreExpectedToHaveNoSession) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"sequencer_primary\"\n"
                                      "comp_ids_without_session = [\"INJECT-TEST\"]\n");
    EXPECT_TRUE(configuration.expects_no_session_for("INJECT-TEST"));
    EXPECT_FALSE(configuration.expects_no_session_for("CLIENT"));
    EXPECT_FALSE(configuration.expects_no_session_for(""));
}

TEST(TestEventsConfigurationTest, TheDelayBeforeAnnouncingSessionsIsRead) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"fix_order_gateway_a\"\n"
                                      "delay_session_announcements_ms = 5000\n");
    EXPECT_EQ(configuration.delay_session_announcements_ms, 5000);
}

TEST(TestEventsConfigurationTest, ANegativeDelayBeforeAnnouncingSessionsIsRefused) {
    EXPECT_THROW(loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"g\"\ndelay_session_announcements_ms = -1\n"), ConfigurationException);
}

TEST(TestEventsConfigurationTest, WithoutTheirKeysTheMatchingEngineDiesApplyingNoOrder) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine_primary\"\n");
    EXPECT_TRUE(configuration.die_applying_cl_ord_id.empty());
    EXPECT_FALSE(configuration.die_applying_once);
    EXPECT_TRUE(configuration.lose_and_regain_lease_after_cl_ord_id.empty());
    EXPECT_FALSE(configuration.hold_sequencer_connections_until_role_decided);
}

TEST(TestEventsConfigurationTest, WhetherTheMatchingEngineHoldsSequencerConnectionsUntilItsRoleIsDecidedIsRead) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine_primary\"\n"
                                      "hold_sequencer_connections_until_role_decided = true\n");
    EXPECT_TRUE(configuration.hold_sequencer_connections_until_role_decided);
}

TEST(TestEventsConfigurationTest, WhetherTheSequencersLeaseTickIsCheckedBetweenMessagesIsRead) {
    const auto unset = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"sequencer_primary\"\n");
    EXPECT_FALSE(unset.lease_tick_not_checked_between_messages) << "the lease tick is checked between messages unless a test says otherwise";
    const auto set = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"sequencer_primary\"\n"
                            "lease_tick_not_checked_between_messages = true\n");
    EXPECT_TRUE(set.lease_tick_not_checked_between_messages);
}

TEST(TestEventsConfigurationTest, TheOrderAfterWhichTheMatchingEngineLosesAndRegainsItsLeaseIsRead) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine_primary\"\n"
                                      "lose_and_regain_lease_after_cl_ord_id = \"BOUNCE-1\"\n");
    EXPECT_EQ(configuration.lose_and_regain_lease_after_cl_ord_id, "BOUNCE-1");
}

TEST(TestEventsConfigurationTest, TheOrderTheMatchingEngineDiesApplyingIsRead) {
    const auto configuration = loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"matching_engine_primary\"\n"
                                      "die_applying_cl_ord_id = \"DIE-1\"\ndie_applying_once = true\n");
    EXPECT_EQ(configuration.die_applying_cl_ord_id, "DIE-1");
    EXPECT_TRUE(configuration.die_applying_once);
}

TEST(TestEventsConfigurationTest, AnEmptyComponentIsRefused) {
    EXPECT_THROW(loaded("[test_events]\nhost = \"127.0.0.1\"\nport = 45123\ncomponent = \"\"\n"), ConfigurationException);
}

} // namespaces
