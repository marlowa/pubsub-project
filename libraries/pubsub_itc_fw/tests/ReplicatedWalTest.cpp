// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file ReplicatedWalTest.cpp
 * @brief Tests of the library's replicated write-ahead log, with two instances joined in memory.
 *
 * Each instance has a WAL of its own in a scratch directory. The messages each sends are encoded, held,
 * and delivered to the other through the same handle_message() an application calls, so decoding is
 * exercised as well. A LeaseVoter stands in for the arbiter. Time is the test's own, so that a lease
 * period or a timeout passes in a step rather than in real time, and promises are kept in memory and
 * written at once.
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <prometheus/client_metric.h>
#include <prometheus/counter.h>
#include <prometheus/gauge.h>

#include <pubsub_itc_fw/BackgroundPromiseRecorderInterface.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/CounterHandle.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/GaugeHandle.hpp>
#include <pubsub_itc_fw/LeasePromiseRecorderInterface.hpp>
#include <pubsub_itc_fw/LeaseTiming.hpp>
#include <pubsub_itc_fw/LeaseVoter.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/ReplicatedWal.hpp>
#include <pubsub_itc_fw/SingleWriterHistogram.hpp>
#include <pubsub_itc_fw/TestEventChannel.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalReader.hpp>
#include <pubsub_itc_fw/tests_common/ScratchDirectory.hpp>

#include <lease_messages.hpp>
#include <pubsub_itc_fw/CommandIdentityInterface.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/LeaderStatement.hpp>
#include <pubsub_itc_fw/LeaseLinksInterface.hpp>
#include <pubsub_itc_fw/LeasePromiseRecord.hpp>
#include <pubsub_itc_fw/LeasePromiseStore.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <replication_messages.hpp>
#include <test_events.hpp>

#include "TestCommandIdentity.hpp"

namespace pubsub_itc_fw::tests {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int32_t test_pair_id = 1;
constexpr int64_t arbiter_id = 99;
constexpr size_t segment_size = 64 * 1024;
constexpr int16_t test_pdu_id = 1000;

// One message on its way, encoded as it would be on the wire.
struct Encoded {
    int16_t pdu_id{0};
    std::vector<uint8_t> bytes;
};

template <typename Message> Encoded encode_message(const Message& message) {
    size_t written = 0;
    size_t needed = 0;
    static_cast<void>(encode(message, nullptr, 0, written, needed));
    Encoded encoded;
    encoded.pdu_id = Message::message_pdu_id;
    encoded.bytes.resize(needed);
    EXPECT_TRUE(encode(message, encoded.bytes.data(), encoded.bytes.size(), written, needed));
    encoded.bytes.resize(written);
    return encoded;
}

// What one instance sent its peer, in order.
struct PeerOutbox : public ReplicationLinksInterface {
    bool connected{true};
    std::deque<Encoded> messages;

    [[nodiscard]] bool peer_connected() const override {
        return connected;
    }
    void send_record_to_peer(const ReplicatedRecord& record) override {
        if (connected) {
            messages.push_back(encode_message(record));
        }
    }
    void send_ack_to_peer(const ConnectionID& /*on*/, const WalAck& ack) override {
        if (connected) {
            messages.push_back(encode_message(ack));
        }
    }
    void send_position_request_to_peer(const LogPositionRequest& request) override {
        if (connected) {
            messages.push_back(encode_message(request));
        }
    }
    void send_position_reply_to_peer(const LogPositionReply& reply) override {
        if (connected) {
            messages.push_back(encode_message(reply));
        }
    }
};

// What one instance's lease rules sent.
struct LeaseOutbox : public LeaseLinksInterface {
    std::vector<LeaseRequest> to_peer;
    std::vector<LeaseRequest> to_third_voter;
    std::vector<LeaseGrant> grants;
    std::vector<LeaseRefusal> refusals;

    void send_request_to_peer(const LeaseRequest& request) override {
        to_peer.push_back(request);
    }
    void send_request_to_third_voter(const LeaseRequest& request) override {
        to_third_voter.push_back(request);
    }
    void send_grant(const ConnectionID& /*connection_id*/, const LeaseGrant& grant) override {
        grants.push_back(grant);
    }
    void send_refusal(const ConnectionID& /*connection_id*/, const LeaseRefusal& refusal) override {
        refusals.push_back(refusal);
    }
};

// What one instance was told.
struct Events : public ReplicatedWalEventsInterface {
    std::vector<ReplicaRole> roles;
    int64_t committed{0};
    std::vector<int64_t> written;
    std::vector<int64_t> discarded_after_seq_nos;

    void role_changed(ReplicaRole /*from*/, ReplicaRole to, int32_t /*epoch*/) override {
        roles.push_back(to);
    }
    void committed_through(int64_t seq_no) override {
        EXPECT_GT(seq_no, committed) << "the committed position went backwards or did not move";
        committed = seq_no;
    }
    void written_as_follower(int64_t seq_no, const WalEntryContents& /*entry*/) override {
        written.push_back(seq_no);
    }
    void discarded_after(int64_t seq_no) override {
        discarded_after_seq_nos.push_back(seq_no);
    }
    void granted_lease_to_peer(Clock::time_point /*at*/) override {}
    void read_at_open(int64_t seq_no, const WalEntryContents& entry) override {
        read_at_open_seq_nos.push_back(seq_no);
        read_at_open_bytes.emplace_back(entry.bytes, entry.bytes + entry.size);
    }
    void checking_for_commands_already_held(int64_t /*last_seq_no*/) override {}
    void identifiers_not_held_in_memory(int /*error*/, size_t /*bytes*/) override {}

    // Each record open() read, and its bytes.
    std::vector<int64_t> read_at_open_seq_nos;
    std::vector<std::vector<uint8_t>> read_at_open_bytes;
};

// Promises kept in memory, as a disk would keep them across a process restart, written at once.
struct KeptPromises : public LeasePromiseRecorderInterface, public BackgroundPromiseRecorderInterface {
    std::optional<LeasePromiseStore::Record> record_kept;
    LeaderStatement statement{};
    std::optional<bool> outcome;

    bool record(const LeasePromiseRecord& promise) override {
        record_kept = LeasePromiseStore::Record{promise.promised_to, promise.until, promise.statement};
        statement = promise.statement;
        return true;
    }
    bool record_in_background(const LeasePromiseRecord& promise) override {
        if (outcome.has_value()) {
            return false;
        }
        outcome = record(promise);
        return true;
    }
    std::optional<bool> background_result() override {
        const std::optional<bool> result = outcome;
        outcome.reset();
        return result;
    }
};

// Every record a WAL holds, by number: its epoch and its bytes.
std::map<int64_t, std::pair<int32_t, std::vector<uint8_t>>> read_wal(const std::string& directory) {
    std::map<int64_t, std::pair<int32_t, std::vector<uint8_t>>> records;
    static_cast<void>(WalReader::replay(directory, WalPosition{0, 0}, [&records](int64_t record_id, const void* payload, size_t size) {
        const std::optional<WalEntryContents> contents = read_wal_entry_contents(payload, size);
        if (contents.has_value()) {
            records[record_id] = {contents->leader_epoch, std::vector<uint8_t>(contents->bytes, contents->bytes + contents->size)};
        }
    }));
    return records;
}

} // namespaces

// Two instances of a pair and an arbiter.
// Stands in for the reading thread a real application uses through PeerCatchUpInterface: the leader asks
// it to send a rejoining follower the records it lacks, and it does so at the next step, reading the
// leader's WAL as it then stands, so that records the leader writes in between are part of what it sends,
// as they are with the real thread. It then tells the leader the follower is caught up. Told to stop, it
// confirms that it has stopped only at the next step, as the real thread confirms by a report.
struct SimulatedCatchUp : public PeerCatchUpInterface {
    bool pending{false};
    bool stopping{false};
    int64_t after{0};
    int started{0};

    void start_peer_catch_up(int64_t after_seq_no) override {
        pending = true;
        after = after_seq_no;
        ++started;
    }
    void stop_peer_catch_up() override {
        pending = false;
        stopping = true;
    }
    [[nodiscard]] bool reading_has_stopped() const override {
        return !pending && !stopping;
    }
};

class Pair {
  public:
    ~Pair() {
        for (int i = 0; i < 2; ++i) {
            wals_[i].reset();
            std::filesystem::remove_all(directories_[i]);
        }
    }

    // With @p with_catch_up_thread, a rejoining follower's missing records are sent through a
    // SimulatedCatchUp, as an application with a reading thread has them sent; without, the leader reads
    // and sends them itself.
    explicit Pair(const std::string& name, bool with_catch_up_thread = false)
        : logger_(FwLogLevel::Info, [this](const std::string& line) { log_.push_back(line); })
        , arbiter_(timing_.period, now_, 0)
        , with_catch_up_thread_(with_catch_up_thread) {
        for (int i = 0; i < 2; ++i) {
            directories_[i] = tests_common::make_scratch_directory(name + "_" + std::to_string(i + 1));
        }
    }

    Pair(const Pair&) = delete;
    Pair& operator=(const Pair&) = delete;

    // Starts instance i, which has its WAL in directory i, keeping the promises it recorded before.
    void start(int i, bool ha_enabled = true) {
        ReplicatedWalConfiguration configuration;
        configuration.owner_name = "TestReplica" + std::to_string(i + 1);
        configuration.wal_directory = directories_[i];
        configuration.wal_segment_size = segment_size;
        configuration.ha_enabled = ha_enabled;
        configuration.pair_id = test_pair_id;
        configuration.instance_id = i + 1;
        configuration.third_voter_id = arbiter_id;
        configuration.third_voter_name = "the arbiter";
        configuration.lease = timing_;
        running_alone_gauges_[i].Set(0.0);
        configuration.running_alone_gauge = GaugeHandle{&running_alone_gauges_[i]};
        epoch_record_histograms_[i] = std::make_unique<SingleWriterHistogram>(std::vector<double>{1, 10, 100, 1000});
        lease_left_histograms_[i] = std::make_unique<SingleWriterHistogram>(std::vector<double>{1, 10, 100, 1000});
        configuration.epoch_record_milliseconds = HistogramHandle{epoch_record_histograms_[i].get()};
        configuration.lease_left_when_leading_milliseconds = HistogramHandle{lease_left_histograms_[i].get()};
        configuration.lease_metrics.leases_run_out = CounterHandle{&leases_run_out_[i]};
        configuration.sync_interval_without_follower = sync_interval_;
        configuration.wal_syncs_without_follower = CounterHandle{&wal_syncs_[i]};
        if (command_identity_ != nullptr) {
            configuration.command_identity = command_identity_;
            configuration.identifiers_reserved = 1000;
        }
        events_[i] = Events{};
        // A write whose outcome the process never read is forgotten with the process.
        kept_[i].outcome.reset();
        wals_[i] = std::make_unique<ReplicatedWal>(configuration, logger_, peer_outboxes_[i], lease_outboxes_[i], events_[i],
                                                   PromisesKeptElsewhere{&kept_[i], kept_[i].record_kept, kept_[i].statement});
        up_[i] = true;
        catch_ups_[i] = SimulatedCatchUp{};
        if (with_catch_up_thread_) {
            wals_[i]->use_peer_catch_up(catch_ups_[i]);
        }
        if (test_events_[i] != nullptr) {
            wals_[i]->report_test_events_to(*test_events_[i]);
        }
        static_cast<void>(wals_[i]->open(now_));
    }

    void start_both() {
        start(0);
        start(1);
        connect();
    }

    // Instance i's process dies: it neither ticks nor answers, and its connection to the peer goes. A
    // process that is killed runs nothing more, so only the survivor is told the connection has gone.
    void crash(int i) {
        wals_[i].reset();
        catch_ups_[i] = SimulatedCatchUp{};
        up_[i] = false;
        lease_outboxes_[i] = LeaseOutbox{};
        disconnect();
    }

    // The connection between the two opens, and each is told.
    void connect() {
        for (PeerOutbox& outbox : peer_outboxes_) {
            outbox.connected = up_[0] && up_[1];
        }
        if (up_[0] && up_[1]) {
            for (const std::unique_ptr<ReplicatedWal>& wal : wals_) {
                wal->on_peer_connection_established(now_);
            }
        }
    }

    // The connection between the two closes: what was on its way is lost, and each is told.
    void disconnect() {
        for (PeerOutbox& outbox : peer_outboxes_) {
            outbox.connected = false;
            outbox.messages.clear();
        }
        for (int i = 0; i < 2; ++i) {
            if (up_[i]) {
                wals_[i]->on_peer_connection_lost(now_);
            }
        }
    }

    // One lease tick for both, with the acknowledgement watch run at every interval within it, then
    // everything delivered.
    void step() {
        for (Clock::duration elapsed{}; elapsed < LeaseTiming::tick_interval; elapsed += ReplicatedWal::acknowledgement_watch_interval) {
            now_ += ReplicatedWal::acknowledgement_watch_interval;
            for (int i = 0; i < 2; ++i) {
                if (up_[i]) {
                    wals_[i]->on_acknowledgement_watch(now_);
                }
            }
        }
        for (int i = 0; i < 2; ++i) {
            if (up_[i]) {
                wals_[i]->on_lease_tick(now_);
            }
        }
        deliver();
        run_catch_ups();
        deliver();
    }

    // Each catch-up that was told to stop confirms that it has stopped, and the leader answers any request
    // it held back until then. Each catch-up that has been started sends the follower the records after
    // its position, up to the last the leader has written, and hands it over.
    void run_catch_ups() {
        for (int i = 0; i < 2; ++i) {
            if (catch_ups_[i].stopping) {
                catch_ups_[i].stopping = false;
                if (up_[i]) {
                    wals_[i]->on_peer_catch_up_stopped(now_);
                }
            }
            if (!up_[i] || !catch_ups_[i].pending || wals_[i]->role() != ReplicaRole::leader) {
                continue;
            }
            const int64_t after = catch_ups_[i].after;
            [[maybe_unused]] const auto end = WalReader::replay(directories_[i], wals_[i]->wal().scan_start_for(after + 1),
                                                                [this, i, after](int64_t record_id, const void* payload, size_t size) {
                                                                    const std::optional<WalEntryContents> contents = read_wal_entry_contents(payload, size);
                                                                    if (record_id <= after || !contents.has_value()) {
                                                                        return;
                                                                    }
                                                                    ReplicatedRecord record{};
                                                                    record.seq_no = record_id;
                                                                    record.leader_epoch = contents->leader_epoch;
                                                                    record.wall_time_ns = contents->wall_time_ns;
                                                                    record.pdu_id = contents->pdu_id;
                                                                    record.payload = BytesView{contents->bytes, contents->size};
                                                                    peer_outboxes_[i].send_record_to_peer(record);
                                                                });
            catch_ups_[i].pending = false;
            wals_[i]->on_peer_caught_up(wals_[i]->last_seq_no(), now_);
        }
    }

    // Delivers every message, both ways, until none is left. Messages from an instance whose sending is
    // held stay where they are.
    void deliver() {
        // Ordinarily a few rounds settle everything. One that never settles, such as a follower and a
        // leader asking and answering for ever, is a fault, and fails here rather than hanging the test.
        constexpr int round_limit = 10'000;
        bool delivered = true;
        for (int round = 0; delivered; ++round) {
            if (round == round_limit) {
                ADD_FAILURE() << "messages were still being exchanged after " << round_limit << " rounds";
                for (int i = 0; i < 2; ++i) {
                    peer_outboxes_[i].messages.clear();
                    lease_outboxes_[i] = LeaseOutbox{};
                }
                return;
            }
            delivered = false;
            for (int i = 0; i < 2; ++i) {
                const int peer = 1 - i;
                delivered = deliver_leases(i, peer) || delivered;
                while (!held_[i] && !peer_outboxes_[i].messages.empty()) {
                    const Encoded message = peer_outboxes_[i].messages.front();
                    peer_outboxes_[i].messages.pop_front();
                    delivered = true;
                    if (up_[peer]) {
                        EXPECT_TRUE(wals_[peer]->handle_message(ConnectionID{}, message.pdu_id, message.bytes.data(), message.bytes.size(), now_));
                    }
                }
            }
        }
    }

    bool deliver_leases(int i, int peer) {
        bool delivered = false;
        const LeaseOutbox sent = std::move(lease_outboxes_[i]);
        lease_outboxes_[i] = LeaseOutbox{};
        for (const LeaseRequest& request : sent.to_peer) {
            delivered = true;
            if (!up_[peer] || !peer_outboxes_[i].connected) {
                continue;
            }
            const Encoded encoded = encode_message(request);
            EXPECT_TRUE(wals_[peer]->handle_message(ConnectionID{}, encoded.pdu_id, encoded.bytes.data(), encoded.bytes.size(), now_));
            const LeaseOutbox answers = std::move(lease_outboxes_[peer]);
            lease_outboxes_[peer] = LeaseOutbox{};
            lease_outboxes_[peer].to_peer = answers.to_peer;
            lease_outboxes_[peer].to_third_voter = answers.to_third_voter;
            for (const LeaseGrant& grant : answers.grants) {
                const Encoded reply = encode_message(grant);
                EXPECT_TRUE(wals_[i]->handle_message(ConnectionID{}, reply.pdu_id, reply.bytes.data(), reply.bytes.size(), now_));
            }
            for (const LeaseRefusal& refusal : answers.refusals) {
                const Encoded reply = encode_message(refusal);
                EXPECT_TRUE(wals_[i]->handle_message(ConnectionID{}, reply.pdu_id, reply.bytes.data(), reply.bytes.size(), now_));
            }
        }
        for (const LeaseRequest& request : sent.to_third_voter) {
            delivered = true;
            if (!arbiter_up_ || !up_[i]) {
                continue;
            }
            // Both arbiters record the leader's statement from the request and say they hold it. The harness keeps one
            // record for both, since they always receive the same requests here.
            const LeaderStatement statement{request.statement_leader_id, request.statement_epoch, request.statement_number, request.peer_may_lead};
            if (statement.leader_id != 0) {
                arbiter_.record_statement(statement);
                if (arbiter_.holds_statement(statement)) {
                    for (const int64_t arbiter_instance : {int64_t{1}, int64_t{2}}) {
                        StatementHeld held{};
                        held.arbiter_instance_id = arbiter_instance;
                        held.pair_id = test_pair_id;
                        held.statement_leader_id = statement.leader_id;
                        held.statement_epoch = statement.epoch;
                        held.statement_number = statement.number;
                        const Encoded confirmation = encode_message(held);
                        EXPECT_TRUE(wals_[i]->handle_message(ConnectionID{}, confirmation.pdu_id, confirmation.bytes.data(), confirmation.bytes.size(), now_));
                    }
                }
            }
            const LeaseVoter::Answer answer = arbiter_.consider(request.candidate_instance_id, request.epoch, now_);
            if (answer.verdict == LeaseVoter::Verdict::Granted) {
                LeaseGrant grant{};
                grant.pair_id = test_pair_id;
                grant.voter_instance_id = arbiter_id;
                grant.epoch = request.epoch;
                grant.request_id = request.request_id;
                grant.echoed_statement_number = 0;
                const Encoded reply = encode_message(grant);
                EXPECT_TRUE(wals_[i]->handle_message(ConnectionID{}, reply.pdu_id, reply.bytes.data(), reply.bytes.size(), now_));
            } else {
                LeaseRefusal refusal{};
                refusal.pair_id = test_pair_id;
                refusal.voter_instance_id = arbiter_id;
                refusal.highest_epoch = answer.highest_epoch;
                refusal.request_id = request.request_id;
                refusal.reason = LeaseRefusalReason::promised_elsewhere;
                const Encoded reply = encode_message(refusal);
                EXPECT_TRUE(wals_[i]->handle_message(ConnectionID{}, reply.pdu_id, reply.bytes.data(), reply.bytes.size(), now_));
            }
        }
        // Answers this instance gave to requests it was sent are delivered with those requests above.
        return delivered;
    }

    bool step_until(int i, ReplicaRole role, int limit = 200) {
        for (int n = 0; n < limit && (!up_[i] || wals_[i]->role() != role); ++n) {
            step();
        }
        return up_[i] && wals_[i]->role() == role;
    }

    // Steps until the leader has said its follower may lead, which a new leadership says only once the
    // follower holds every record. Until then the follower may not take over if the leader dies.
    bool step_until_follower_may_lead(int leader, int limit = 100) {
        for (int n = 0; n < limit; ++n) {
            if (up_[leader] && wals_[leader]->says_follower_may_lead()) {
                return true;
            }
            step();
        }
        return false;
    }

    // Steps until the follower's WAL agrees with the leader's and every record has been acknowledged.
    bool step_until_follower_holds_everything(int leader, int limit = 100) {
        for (int n = 0; n < limit; ++n) {
            const int follower = 1 - leader;
            if (wals_[follower]->last_seq_no() == wals_[leader]->last_seq_no() && wals_[leader]->waits_for_follower() &&
                wals_[leader]->committed_through() >= wals_[leader]->last_seq_no()) {
                return true;
            }
            step();
        }
        return false;
    }

    // Appends a record of type @p pdu_id holding @p bytes on instance @p i, as its leader.
    int64_t append_record(int i, int16_t pdu_id, const std::vector<uint8_t>& bytes) {
        const int64_t seq_no = wals_[i]->append(pdu_id, bytes.data(), bytes.size(), 0, now_);
        deliver();
        return seq_no;
    }

    int64_t append(int i, uint8_t marker) {
        const std::vector<uint8_t> bytes{marker, static_cast<uint8_t>(marker + 1), static_cast<uint8_t>(marker + 2)};
        const int64_t seq_no = wals_[i]->append(test_pdu_id, bytes.data(), bytes.size(), 0, now_);
        deliver();
        return seq_no;
    }

    void advance(Clock::duration by) {
        now_ += by;
    }

    // Whether any line logged since the last forget_log() contains @p text.
    [[nodiscard]] bool logged(const std::string& text) {
        logger_.flush();
        return std::any_of(log_.begin(), log_.end(), [&text](const std::string& line) { return line.find(text) != std::string::npos; });
    }

    void forget_log() {
        logger_.flush();
        log_.clear();
    }

    [[nodiscard]] double running_alone_gauge(int i) const {
        return running_alone_gauges_[i].Value();
    }

    // How many epochs instance @p i has recorded, and how long they took in all, in milliseconds.
    [[nodiscard]] prometheus::ClientMetric::Histogram epoch_records(int i) const {
        return epoch_record_histograms_[i]->collect().histogram;
    }

    // How many times instance @p i acted on taking the lead, and the lease it had left each time, in all, in milliseconds.
    [[nodiscard]] prometheus::ClientMetric::Histogram lease_left_when_leading(int i) const {
        return lease_left_histograms_[i]->collect().histogram;
    }

    LeaseTiming timing_{};
    Clock::time_point now_{};
    std::vector<std::string> log_;
    QuillLogger logger_;
    std::string directories_[2];
    PeerOutbox peer_outboxes_[2];
    LeaseOutbox lease_outboxes_[2];
    Events events_[2];
    KeptPromises kept_[2];
    std::unique_ptr<ReplicatedWal> wals_[2];
    bool up_[2]{false, false};
    // While set, what instance i sends its peer is held rather than delivered.
    bool held_[2]{false, false};
    LeaseVoter arbiter_;
    bool arbiter_up_{true};
    bool with_catch_up_thread_{false};
    SimulatedCatchUp catch_ups_[2];
    // Where each instance reports its test events, if anywhere.
    TestEventChannel* test_events_[2]{nullptr, nullptr};
    // How each instance reads a command's identity, if it keeps a record of commands.
    const CommandIdentityInterface* command_identity_{nullptr};
    // What each instance sets its running_alone_gauge to.
    prometheus::Gauge running_alone_gauges_[2];
    std::unique_ptr<SingleWriterHistogram> epoch_record_histograms_[2];
    std::unique_ptr<SingleWriterHistogram> lease_left_histograms_[2];
    prometheus::Counter leases_run_out_[2];
    // How often each instance's WAL is synced to disk while it leads without its follower, and how many such syncs it
    // has counted.
    std::chrono::milliseconds sync_interval_{1000};
    prometheus::Counter wal_syncs_[2];
};

TEST(ReplicatedWalTest, ALeaderWithNoFollowerKeepsSayingSoOnceAMinute) {
    Pair pair("replicated_wal_without_standby_reports");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    pair.crash(1);
    const int steps_in_a_minute = static_cast<int>(ReplicatedWal::report_without_standby_interval / LeaseTiming::tick_interval);
    for (int step = 0; step < steps_in_a_minute - 5; ++step) {
        pair.step();
    }
    EXPECT_FALSE(pair.logged("still trading without a standby")) << "said before a minute had passed";
    for (int step = 0; step < 10; ++step) {
        pair.step();
    }
    EXPECT_TRUE(pair.logged("still trading without a standby"));
    EXPECT_EQ(pair.wals_[0]->role(), ReplicaRole::leader) << "losing the standby must not cost the lead";
}

TEST(ReplicatedWalTest, AnInstanceRunningAloneLeadsAtOnceAndCommitsEachRecordOnceWritten) {
    Pair pair("replicated_wal_alone");
    pair.start(0, /*ha_enabled=*/false);
    ASSERT_EQ(pair.wals_[0]->role(), ReplicaRole::leader);
    const int64_t seq_no = pair.append(0, 10);
    EXPECT_EQ(seq_no, 1);
    EXPECT_EQ(pair.events_[0].committed, 1);
    EXPECT_EQ(pair.wals_[0]->next_seq_no(), 2);
    EXPECT_EQ(pair.running_alone_gauge(0), 0.0) << "an instance with HA off has no follower to be without";
}

TEST(ReplicatedWalTest, RecordingTheEpochIsTimedAndAnInstanceRunningAloneRecordsNoLeaseLeft) {
    Pair pair("replicated_wal_epoch_metrics_alone");
    pair.start(0, /*ha_enabled=*/false);
    ASSERT_EQ(pair.wals_[0]->role(), ReplicaRole::leader);
    EXPECT_EQ(pair.epoch_records(0).sample_count, 1U) << "the epoch it leads at is recorded once";
    EXPECT_EQ(pair.lease_left_when_leading(0).sample_count, 0U) << "an instance running alone holds no lease";
}

TEST(ReplicatedWalTest, TheInstanceThatTakesTheLeadRecordsTheLeaseItHadLeftAfterRecordingItsEpoch) {
    Pair pair("replicated_wal_epoch_metrics_pair");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    EXPECT_GE(pair.epoch_records(0).sample_count, 1U);
    const prometheus::ClientMetric::Histogram left = pair.lease_left_when_leading(0);
    ASSERT_EQ(left.sample_count, 1U) << "it took the lead once";
    EXPECT_GT(left.sample_sum, 0.0) << "an epoch recorded on an idle disk leaves most of the lease";
    EXPECT_EQ(pair.lease_left_when_leading(1).sample_count, 0U) << "the instance that follows never acted on a lease";
}

TEST(ReplicatedWalTest, TheLeaseAgentIsGivenTheMetricsInTheConfiguration) {
    Pair pair("replicated_wal_lease_metrics");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    pair.disconnect();
    pair.arbiter_up_ = false;
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::follower)) << "a leader cut off from both voters stops leading";
    EXPECT_EQ(pair.leases_run_out_[0].Value(), 1.0) << "the lease that ran out is counted through the configuration";
}

TEST(ReplicatedWalTest, OpeningTheWalShowsTheApplicationEveryRecordItHoldsInOrder) {
    Pair pair("replicated_wal_read_at_open");
    pair.start(0, /*ha_enabled=*/false);
    EXPECT_TRUE(pair.events_[0].read_at_open_seq_nos.empty()) << "a new WAL holds no record";
    for (uint8_t marker = 10; marker < 40; marker += 10) {
        static_cast<void>(pair.append(0, marker));
    }
    pair.crash(0);
    pair.start(0, /*ha_enabled=*/false);

    EXPECT_EQ(pair.events_[0].read_at_open_seq_nos, (std::vector<int64_t>{1, 2, 3}));
    ASSERT_EQ(pair.events_[0].read_at_open_bytes.size(), 3U);
    EXPECT_EQ(pair.events_[0].read_at_open_bytes[1], (std::vector<uint8_t>{20, 21, 22})) << "the application is shown each record's own bytes";
}

namespace {

// Records each test event sent, decoding RoleChanged and LeaseChanged.
struct RecordingTestEventLinks : public TestEventLinksInterface {
    void send_test_event([[maybe_unused]] const ConnectionID& connection, int16_t pdu_id, const uint8_t* bytes, size_t size) override {
        std::array<uint8_t, 256> arena_storage{};
        BumpAllocator arena(arena_storage.data(), arena_storage.size());
        size_t consumed = 0;
        size_t arena_needed = 0;
        pdu_ids.push_back(pdu_id);
        if (pdu_id == RunningAloneChanged::message_pdu_id) {
            RunningAloneChangedView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            running_alone.push_back(view.running_alone);
        } else if (pdu_id == PeerMayLeadChanged::message_pdu_id) {
            PeerMayLeadChangedView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            peer_may_lead.push_back(view.peer_may_lead);
        } else if (pdu_id == RoleChanged::message_pdu_id) {
            RoleChangedView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            changes.push_back(Change{std::string(view.owner), view.instance, view.from_role, view.to_role, view.epoch});
        } else if (pdu_id == LeaseChanged::message_pdu_id) {
            LeaseChangedView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            lease_changes.push_back(LeaseEvent{std::string(view.owner), view.instance, view.change, view.granted_by, view.epoch});
        } else if (pdu_id == WalsAgree::message_pdu_id) {
            WalsAgreeView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            wals_agree.push_back(view.side);
        } else if (pdu_id == RecordsDiscarded::message_pdu_id) {
            RecordsDiscardedView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            records_discarded.emplace_back(view.first, view.last);
        } else if (pdu_id == FollowerHandedOver::message_pdu_id) {
            FollowerHandedOverView view{};
            ASSERT_TRUE(decode(view, bytes, size, consumed, arena, arena_needed));
            handed_over_through.push_back(view.through);
        }
    }
    struct Change {
        std::string owner;
        int64_t instance;
        LeadershipRole from;
        LeadershipRole to;
        int32_t epoch;
    };
    struct LeaseEvent {
        std::string owner;
        int64_t instance;
        LeaseChange change;
        Voter granted_by;
        int32_t epoch;
    };
    std::vector<Change> changes;
    std::vector<LeaseEvent> lease_changes;
    // Every message sent, by id, in order; and the value of each RunningAloneChanged and PeerMayLeadChanged.
    std::vector<int16_t> pdu_ids;
    std::vector<bool> running_alone;
    std::vector<bool> peer_may_lead;
    // Each WalsAgree's side, each RecordsDiscarded's first and last record, and each FollowerHandedOver's last record.
    std::vector<WalSide> wals_agree;
    std::vector<std::pair<int64_t, int64_t>> records_discarded;
    std::vector<int64_t> handed_over_through;
};

// A channel for one instance's test events, connected to a test, and what it has sent.
struct ReportedEvents {
    RecordingTestEventLinks links;
    TestEventChannel channel{links, "test_component", 1, "TestThread"};

    ReportedEvents() {
        static_cast<void>(channel.on_connection_established(ConnectionID{3, std::string(TestEventChannel::service_name)}));
    }
};

} // un-named namespace

TEST(ReplicatedWalTest, EachChangeOfRoleIsReportedAsATestEventAndThePresentRoleWhenAsked) {
    RecordingTestEventLinks links;
    TestEventChannel channel(links, "test_component", 1, "TestThread");
    channel.on_connection_established(ConnectionID{3, std::string(TestEventChannel::service_name)});
    Pair pair("replicated_wal_test_events");
    pair.test_events_[0] = &channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_EQ(links.changes.size(), 1U);
    EXPECT_EQ(links.changes[0].owner, "TestReplica1");
    EXPECT_EQ(links.changes[0].instance, 1);
    EXPECT_EQ(links.changes[0].from, LeadershipRole::Unknown);
    EXPECT_EQ(links.changes[0].to, LeadershipRole::Leader);
    EXPECT_EQ(links.changes[0].epoch, pair.wals_[0]->epoch());

    pair.wals_[0]->report_role_to_test_events();
    ASSERT_EQ(links.changes.size(), 2U);
    EXPECT_EQ(links.changes[1].from, LeadershipRole::Unknown);
    EXPECT_EQ(links.changes[1].to, LeadershipRole::Leader);
}

TEST(ReplicatedWalTest, TheLeaseAgentReportsAskingToLeadAndTheGrantThatMadeItLeader) {
    RecordingTestEventLinks links;
    TestEventChannel channel(links, "test_component", 1, "TestThread");
    channel.on_connection_established(ConnectionID{3, std::string(TestEventChannel::service_name)});
    Pair pair("replicated_wal_lease_events");
    pair.test_events_[0] = &channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_GE(links.lease_changes.size(), 2U);
    EXPECT_EQ(links.lease_changes.front().change, LeaseChange::AskingToLead);
    EXPECT_EQ(links.lease_changes.front().instance, 1);
    EXPECT_EQ(links.lease_changes.front().granted_by, Voter::NoVoter);
    const auto& granted = links.lease_changes.back();
    EXPECT_EQ(granted.change, LeaseChange::Granted);
    EXPECT_NE(granted.granted_by, Voter::NoVoter);
    EXPECT_EQ(granted.epoch, pair.wals_[0]->epoch());
}

TEST(ReplicatedWalTest, ARecordIsCommittedOnlyOnceTheFollowerAcknowledgesIt) {
    Pair pair("replicated_wal_ack");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until(1, ReplicaRole::follower));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));

    // The follower's acknowledgements are held: the record reaches it and is written, but not committed.
    pair.held_[1] = true;
    const int64_t seq_no = pair.append(0, 20);
    EXPECT_EQ(pair.wals_[1]->last_seq_no(), seq_no);
    EXPECT_LT(pair.events_[0].committed, seq_no);

    pair.held_[1] = false;
    pair.deliver();
    EXPECT_EQ(pair.events_[0].committed, seq_no);

    // The two WALs hold the same record: the same number, epoch and bytes.
    const auto leader_records = read_wal(pair.directories_[0]);
    const auto follower_records = read_wal(pair.directories_[1]);
    ASSERT_EQ(follower_records.count(seq_no), 1U);
    EXPECT_EQ(follower_records.at(seq_no), leader_records.at(seq_no));
    EXPECT_EQ(follower_records.at(seq_no).first, pair.wals_[0]->epoch());
}

TEST(ReplicatedWalTest, TheFollowerWritesNothingAfterAMissingRecordUntilTheTwoWalsAgreeAgain) {
    Pair pair("replicated_wal_gap");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));

    // The leader's next record is lost on the way, as if dropped: the one after it would leave a gap.
    pair.held_[0] = true;
    const int64_t lost = pair.append(0, 30);
    pair.peer_outboxes_[0].messages.clear();
    pair.held_[0] = false;
    const int64_t after = pair.append(0, 40);
    EXPECT_EQ(pair.wals_[1]->last_seq_no(), lost - 1) << "the follower wrote a record after a missing one";

    // It asks again where the WALs agree, and is sent both.
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(pair.wals_[1]->last_seq_no(), after);
    EXPECT_EQ(read_wal(pair.directories_[1]), read_wal(pair.directories_[0]));
}

namespace {

// Appends records on instance @p i until its WAL has records beyond its first segment: the writer is
// then in the second segment or a later one.
void append_beyond_the_first_segment(Pair& pair, int i) {
    for (int count = 0; count < 100'000 && pair.wals_[i]->wal().write_position().segment < 1; ++count) {
        static_cast<void>(pair.append(i, 60));
    }
    ASSERT_GE(pair.wals_[i]->wal().write_position().segment, 1U);
}

} // namespaces

TEST(ReplicatedWalTest, AFollowerWhoseWalHasLostItsFirstSegmentDiscardsEveryRecordAndIsSentThemAgain) {
    Pair pair("replicated_wal_first_segment_lost");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    append_beyond_the_first_segment(pair, 0);
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    const int64_t last = pair.wals_[0]->last_seq_no();

    pair.crash(1);
    ASSERT_TRUE(std::filesystem::remove(pair.directories_[1] + "/wal_000000.log"));
    pair.start(1);
    EXPECT_TRUE(pair.logged("Discarding every record from 1 to")) << "a WAL without its first segment has a gap before its first record";
    pair.connect();

    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(pair.wals_[1]->last_seq_no(), last);
    EXPECT_EQ(read_wal(pair.directories_[1]), read_wal(pair.directories_[0]));
}

TEST(ReplicatedWalTest, AnInstanceRunningAloneRefusesAWalWithAGapAndNamesTheMissingSegmentFile) {
    Pair pair("replicated_wal_alone_first_segment_lost");
    pair.start(0, /*ha_enabled=*/false);
    append_beyond_the_first_segment(pair, 0);
    pair.crash(0);
    const std::string missing = pair.directories_[0] + "/wal_000000.log";
    ASSERT_TRUE(std::filesystem::remove(missing));

    try {
        pair.start(0, /*ha_enabled=*/false);
        FAIL() << "an instance that leads alone opened a WAL with a gap, and would have discarded records no leader can send again";
    } catch (const PubSubItcException& refused) {
        const std::string message = refused.what();
        EXPECT_NE(message.find(missing), std::string::npos) << message;
        EXPECT_NE(message.find("It does not start"), std::string::npos) << message;
    }
    EXPECT_TRUE(std::filesystem::exists(pair.directories_[0] + "/wal_000001.log")) << "nothing was discarded";
}

TEST(ReplicatedWalTest, AFollowerThatStopsAcknowledgingIsLeftBehindOnlyOnceAVoterConfirmsTheStatement) {
    ReportedEvents leader_events;
    Pair pair("replicated_wal_alone_after_stall");
    pair.test_events_[0] = &leader_events.channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));
    leader_events.links.running_alone.clear();
    leader_events.links.peer_may_lead.clear();

    // The follower stalls: it receives records and acknowledges none.
    pair.held_[1] = true;
    const int64_t seq_no = pair.append(0, 50);
    pair.advance(ReplicatedWal::follower_acknowledgement_timeout);
    pair.wals_[0]->on_acknowledgement_watch(pair.now_);
    EXPECT_EQ(leader_events.links.running_alone, std::vector<bool>{true});
    EXPECT_EQ(leader_events.links.peer_may_lead, std::vector<bool>{false});
    EXPECT_LT(pair.events_[0].committed, seq_no) << "committed before a voter confirmed that the follower may not lead";
    EXPECT_EQ(pair.running_alone_gauge(0), 1.0);

    // The statement goes to the arbiter with the leader's next renewal, and the grant confirms it.
    for (int n = 0; n < 20 && pair.events_[0].committed < seq_no; ++n) {
        pair.step();
    }
    EXPECT_EQ(pair.events_[0].committed, seq_no);

    // The follower recovers: it acknowledges everything, and the leader says it may lead again.
    pair.held_[1] = false;
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(leader_events.links.running_alone, (std::vector<bool>{true, false}));
    EXPECT_EQ(pair.running_alone_gauge(0), 0.0);
    for (int n = 0; n < 20 && leader_events.links.peer_may_lead.size() < 2; ++n) {
        pair.step();
    }
    EXPECT_EQ(leader_events.links.peer_may_lead, (std::vector<bool>{false, true}));
}

TEST(ReplicatedWalTest, RunningAloneAndWhatTheLeaderSaysOfItsFollowerAreReportedAsTestEvents) {
    RecordingTestEventLinks links;
    TestEventChannel channel(links, "test_component", 1, "TestThread");
    channel.on_connection_established(ConnectionID{3, std::string(TestEventChannel::service_name)});
    Pair pair("replicated_wal_alone_events");
    pair.test_events_[0] = &channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));
    EXPECT_NE(std::find(links.pdu_ids.begin(), links.pdu_ids.end(), WalsAgree::message_pdu_id), links.pdu_ids.end())
        << "the leader did not report that the follower's WAL agrees with its own";
    links.running_alone.clear();
    links.peer_may_lead.clear();

    pair.held_[1] = true;
    pair.append(0, 50);
    pair.advance(ReplicatedWal::follower_acknowledgement_timeout);
    pair.wals_[0]->on_acknowledgement_watch(pair.now_);
    ASSERT_EQ(links.running_alone, std::vector<bool>{true});
    ASSERT_EQ(links.peer_may_lead, std::vector<bool>{false});

    pair.held_[1] = false;
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    for (int n = 0; n < 20 && links.peer_may_lead.size() < 2; ++n) {
        pair.step();
    }
    EXPECT_EQ(links.running_alone, (std::vector<bool>{true, false}));
    EXPECT_EQ(links.peer_may_lead, (std::vector<bool>{false, true}));
}

TEST(ReplicatedWalTest, TheRunningAloneGaugeReadsOneWhileTheLeaderHasNoFollowerConnected) {
    Pair pair("replicated_wal_gauge_no_follower");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(pair.running_alone_gauge(0), 0.0) << "the leader waits for a follower that keeps up";
    EXPECT_EQ(pair.running_alone_gauge(1), 0.0) << "an instance that follows has no follower to be without";

    pair.forget_log();
    pair.crash(1);
    EXPECT_EQ(pair.running_alone_gauge(0), 1.0) << "the leader carries on without its follower and the gauge does not say so";
    EXPECT_TRUE(pair.logged("committing records without waiting for the follower -- no follower is connected"));

    // A record is committed without the follower once a voter confirms that the follower may not lead.
    const int64_t seq_no = pair.append(0, 60);
    for (int n = 0; n < 20 && pair.events_[0].committed < seq_no; ++n) {
        pair.step();
    }
    EXPECT_EQ(pair.events_[0].committed, seq_no);
    EXPECT_EQ(pair.running_alone_gauge(0), 1.0);

    // The follower restarts, is sent what it missed, and acknowledges everything.
    pair.start(1);
    pair.connect();
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(pair.running_alone_gauge(0), 0.0);
    EXPECT_TRUE(pair.logged("waiting for the follower's acknowledgements again"));
}

// docs/bug_list.md, BUG-0135. While the leader commits records without waiting for its follower, they are on its machine
// only, so its WAL is synced to disk at an interval; while the follower holds every record, it is not.
TEST(ReplicatedWalTest, TheWalIsSyncedToDiskOnlyWhileTheLeaderCommitsWithoutItsFollower) {
    Pair pair("replicated_wal_synced_without_follower");
    pair.sync_interval_ = std::chrono::milliseconds{20};
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_FALSE(pair.wals_[0]->syncing_to_disk()) << "the follower holds every record, so the leader's WAL needs no sync";
    EXPECT_FALSE(pair.wals_[1]->syncing_to_disk()) << "an instance that follows is never synced at an interval";

    pair.forget_log();
    pair.crash(1);
    EXPECT_TRUE(pair.wals_[0]->syncing_to_disk()) << "the leader carries on without its follower, and its WAL is not synced";
    EXPECT_TRUE(pair.logged("syncing the WAL to disk every 20 ms while records exist on this machine only"));
    // The helper syncs on the real clock; the leader counts the syncs as it is called.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
    while (pair.wal_syncs_[0].Value() < 3 && std::chrono::steady_clock::now() < deadline) {
        static_cast<void>(pair.append(0, 61));
        pair.step();
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    EXPECT_GE(pair.wal_syncs_[0].Value(), 3.0) << "the leader's WAL was not synced every 20 ms while it was without its follower";
    EXPECT_FALSE(pair.logged("a sync of the WAL to disk failed"));

    // The follower restarts, is sent what it missed, and acknowledges everything.
    pair.start(1);
    pair.connect();
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_FALSE(pair.wals_[0]->syncing_to_disk()) << "the follower holds every record again, and the leader's WAL is still synced";
    EXPECT_TRUE(pair.logged("no longer syncing the WAL to disk at an interval"));
}

TEST(ReplicatedWalTest, TheRunningAloneGaugeStaysAtOneWhenAFollowerThatFellBehindDisconnects) {
    Pair pair("replicated_wal_gauge_behind_then_gone");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));

    pair.held_[1] = true;
    static_cast<void>(pair.append(0, 70));
    pair.advance(ReplicatedWal::follower_acknowledgement_timeout);
    pair.wals_[0]->on_acknowledgement_watch(pair.now_);
    ASSERT_EQ(pair.running_alone_gauge(0), 1.0);
    EXPECT_TRUE(pair.logged("committing records without waiting for the follower -- the follower is too far behind"));

    pair.forget_log();
    pair.held_[1] = false;
    pair.disconnect();
    EXPECT_EQ(pair.running_alone_gauge(0), 1.0) << "the follower has gone, and the leader is still without it";
    EXPECT_TRUE(pair.logged("still committing records without waiting for the follower -- now because no follower is connected"));
    EXPECT_FALSE(pair.logged("waiting for the follower's acknowledgements again"));
}

TEST(ReplicatedWalTest, ARejoiningFollowerDiscardsTheRecordsOfAnOlderLeadershipAndTakesItsLeaders) {
    ReportedEvents follower_events;
    Pair pair("replicated_wal_repair");
    pair.test_events_[1] = &follower_events.channel;
    // Before either starts: both hold records 1 to 3 from epoch 1. Instance 2 also holds 4 and 5 from
    // epoch 1, which its leader never had; instance 1 holds 4 to 6 from epoch 2.
    {
        Wal first;
        Wal second;
        first.open(pair.directories_[0], segment_size);
        second.open(pair.directories_[1], segment_size);
        const uint8_t old_bytes[] = {1};
        const uint8_t new_bytes[] = {2};
        for (int64_t seq_no = 1; seq_no <= 3; ++seq_no) {
            first.append(seq_no, test_pdu_id, old_bytes, 1, 0, 1);
            second.append(seq_no, test_pdu_id, old_bytes, 1, 0, 1);
        }
        for (int64_t seq_no = 4; seq_no <= 5; ++seq_no) {
            second.append(seq_no, test_pdu_id, old_bytes, 1, 0, 1);
        }
        for (int64_t seq_no = 4; seq_no <= 6; ++seq_no) {
            first.append(seq_no, test_pdu_id, new_bytes, 1, 0, 2);
        }
    }
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));

    ASSERT_EQ(pair.events_[1].discarded_after_seq_nos.size(), 1U);
    EXPECT_EQ(pair.events_[1].discarded_after_seq_nos[0], 3);
    EXPECT_EQ(follower_events.links.records_discarded, (std::vector<std::pair<int64_t, int64_t>>{{4, 5}}));
    const auto follower_records = read_wal(pair.directories_[1]);
    EXPECT_EQ(follower_records, read_wal(pair.directories_[0]));
    EXPECT_EQ(follower_records.at(5).first, 2);
}

// A follower whose WAL is cut back and written again from its leader's can hold a command at a new position
// while its record of commands still holds the old one, which now holds another record. The WAL then searches,
// and finds the command where it now is; a command that was discarded is not found
// (docs/availability/one_check_against_sequencing_twice.md, section 3.2).
TEST(ReplicatedWalTest, AfterTheWalIsCutBackACommandWrittenAgainElsewhereIsFoundAndOneDiscardedIsNot) {
    const TestCommandIdentity identity;
    Pair pair("replicated_wal_cut_back_commands");
    pair.command_identity_ = &identity;
    // Both hold records 1 to 3 from epoch 1. Instance 2 also holds the commands X and Y at 4 and 5, from epoch
    // 1, which its leader never had; instance 1 holds Z at 4 and X at 5, from epoch 2.
    {
        Wal first;
        Wal second;
        first.open(pair.directories_[0], segment_size);
        second.open(pair.directories_[1], segment_size);
        const uint8_t other_bytes[] = {1};
        for (int64_t seq_no = 1; seq_no <= 3; ++seq_no) {
            first.append(seq_no, test_pdu_id, other_bytes, 1, 0, 1);
            second.append(seq_no, test_pdu_id, other_bytes, 1, 0, 1);
        }
        const auto append_command = [](Wal& wal, int64_t seq_no, const std::string& command, int32_t epoch) {
            const std::vector<uint8_t> bytes = test_command_bytes(command);
            wal.append(seq_no, test_command_pdu_id, bytes.data(), static_cast<int>(bytes.size()), 0, epoch);
        };
        append_command(second, 4, "X", 1);
        append_command(second, 5, "Y", 1);
        append_command(first, 4, "Z", 2);
        append_command(first, 5, "X", 2);
    }
    pair.start(0);
    pair.start(1);
    // Instance 2's record is built from its WAL as it was, before the repair.
    pair.wals_[1]->start_building_record_of_commands();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (pair.wals_[1]->record_of_commands() == nullptr) {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the record of commands was not built";
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        pair.wals_[1]->take_record_of_commands_if_built();
    }
    pair.connect();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_EQ(pair.events_[1].discarded_after_seq_nos.size(), 1U);

    constexpr int64_t the_whole_wal = std::numeric_limits<int64_t>::min();
    EXPECT_TRUE(pair.wals_[1]->holds_command("X", the_whole_wal)) << "X is in the follower's WAL, at 5 now rather than 4";
    EXPECT_TRUE(pair.wals_[1]->holds_command("Z", the_whole_wal));
    EXPECT_FALSE(pair.wals_[1]->holds_command("Y", the_whole_wal)) << "Y was discarded";
    EXPECT_GE(pair.wals_[1]->command_check_counts().other_command_at_position, 2);
}

namespace {

// Waits for instance @p i of @p pair to take over its record of commands, once its thread has built it.
::testing::AssertionResult record_of_commands_built(Pair& pair, int i) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{10};
    while (pair.wals_[i]->record_of_commands() == nullptr) {
        if (std::chrono::steady_clock::now() >= deadline) {
            return ::testing::AssertionFailure() << "the record of commands was not built";
        }
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
        pair.wals_[i]->take_record_of_commands_if_built();
    }
    return ::testing::AssertionSuccess();
}

// What the record holds after an order O1, its first cancel C1, a second cancel C2 for it, a cancel C3 for an order the
// WAL does not hold, and an order O2 with no cancel: an entry for O1, C1 and O2 only, and O1 marked as having a cancel
// (docs/availability/the_record_of_commands_never_stops_trading.md, section 3).
void expect_entries_for_orders_and_first_cancels_only(ReplicatedWal& wal) {
    constexpr int64_t the_whole_wal = std::numeric_limits<int64_t>::min();
    EXPECT_TRUE(wal.holds_command("O1", the_whole_wal));
    EXPECT_TRUE(wal.holds_command("C1", the_whole_wal)) << "the first cancel of an order the WAL holds has an entry";
    EXPECT_FALSE(wal.holds_command("C2", the_whole_wal)) << "a second cancel for the same order has none";
    EXPECT_FALSE(wal.holds_command("C3", the_whole_wal)) << "a cancel for an order the WAL does not hold has none";
    EXPECT_TRUE(wal.holds_command("O2", the_whole_wal));
    EXPECT_TRUE(wal.order_has_cancel("O1"));
    EXPECT_FALSE(wal.order_has_cancel("O2"));
    EXPECT_FALSE(wal.order_has_cancel("NO-SUCH-ORDER"));
    ASSERT_NE(wal.record_of_commands(), nullptr);
    EXPECT_EQ(wal.record_of_commands()->size(), 3U) << "entries for O1, C1 and O2";
}

} // namespaces

// The record built again from the WAL at start gives cancels the same entries the leader gave them as it wrote them.
TEST(ReplicatedWalTest, TheRecordBuiltFromTheWalHoldsOrdersAndTheirFirstCancelsOnly) {
    const TestCommandIdentity identity;
    Pair pair("replicated_wal_cancels_rebuilt");
    pair.command_identity_ = &identity;
    {
        Wal wal;
        wal.open(pair.directories_[0], segment_size);
        const auto append = [&wal](int64_t seq_no, int16_t pdu_id, const std::vector<uint8_t>& bytes) {
            wal.append(seq_no, pdu_id, bytes.data(), static_cast<int>(bytes.size()), 0, 1);
        };
        append(1, test_command_pdu_id, test_command_bytes("O1"));
        append(2, test_cancel_pdu_id, test_cancel_bytes("C1", "O1"));
        append(3, test_cancel_pdu_id, test_cancel_bytes("C2", "O1"));
        append(4, test_cancel_pdu_id, test_cancel_bytes("C3", "NO-SUCH-ORDER"));
        append(5, test_command_pdu_id, test_command_bytes("O2"));
    }
    pair.start(0);
    pair.wals_[0]->start_building_record_of_commands();
    ASSERT_TRUE(record_of_commands_built(pair, 0));
    expect_entries_for_orders_and_first_cancels_only(*pair.wals_[0]);
}

// The leader gives each cancel an entry, or none, by the same rule as it writes it.
TEST(ReplicatedWalTest, TheLeaderGivesEntriesToOrdersAndTheirFirstCancelsOnlyAsItWritesThem) {
    const TestCommandIdentity identity;
    Pair pair("replicated_wal_cancels_written");
    pair.command_identity_ = &identity;
    pair.start_both();
    pair.wals_[0]->start_building_record_of_commands();
    ASSERT_TRUE(record_of_commands_built(pair, 0));
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));
    static_cast<void>(pair.append_record(0, test_command_pdu_id, test_command_bytes("O1")));
    static_cast<void>(pair.append_record(0, test_cancel_pdu_id, test_cancel_bytes("C1", "O1")));
    static_cast<void>(pair.append_record(0, test_cancel_pdu_id, test_cancel_bytes("C2", "O1")));
    static_cast<void>(pair.append_record(0, test_cancel_pdu_id, test_cancel_bytes("C3", "NO-SUCH-ORDER")));
    static_cast<void>(pair.append_record(0, test_command_pdu_id, test_command_bytes("O2")));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    expect_entries_for_orders_and_first_cancels_only(*pair.wals_[0]);
}

// docs/availability/another_cancel_after_a_refusal.md: the leader, the follower and a record built again from the WAL free the
// same orders, through a long random run of orders, cancels, refusals and refusals reported twice.
TEST(ReplicatedWalTest, TheLeaderTheFollowerAndARebuiltRecordFreeTheSameOrdersAfterRefusals) {
    const TestCommandIdentity identity;
    Pair pair("replicated_wal_refused_cancels");
    pair.command_identity_ = &identity;
    pair.start_both();
    for (int i = 0; i < 2; ++i) {
        pair.wals_[i]->start_building_record_of_commands();
        ASSERT_TRUE(record_of_commands_built(pair, i));
    }
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));

    std::mt19937 random(20'261'213); // NOLINT(cert-msc32-c,cert-msc51-cpp) -- a fixed seed, so that a failure repeats exactly
    constexpr int orders = 12;
    // What each order's mark should be, and which refusals have freed an order, worked out here by the rule as documented.
    std::vector<bool> has_cancel(orders, false);
    std::vector<std::pair<std::string, int>> cancels;
    std::set<std::string> freed_by;
    for (int order = 0; order < orders; ++order) {
        static_cast<void>(pair.append_record(0, test_command_pdu_id, test_command_bytes("O" + std::to_string(order))));
    }
    for (int step = 0; step < 400; ++step) {
        const int order = static_cast<int>(random() % orders);
        const std::string order_name = "O" + std::to_string(order);
        if (random() % 2 == 0 || cancels.empty()) {
            const std::string cancel = "C" + std::to_string(step);
            static_cast<void>(pair.append_record(0, test_cancel_pdu_id, test_cancel_bytes(cancel, order_name)));
            if (!has_cancel[order]) {
                has_cancel[order] = true;
                cancels.emplace_back(cancel, order);
            }
        } else {
            const auto& [cancel, its_order] = cancels[random() % cancels.size()];
            static_cast<void>(pair.append_record(0, test_refusal_pdu_id, test_cancel_bytes(cancel, "O" + std::to_string(its_order))));
            if (freed_by.insert(cancel).second) {
                has_cancel[its_order] = false;
            }
        }
    }
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_GT(freed_by.size(), 20U) << "the run freed too few orders to show anything";

    const auto expect_the_record = [&](ReplicatedWal& wal, const char* which) {
        constexpr int64_t the_whole_wal = std::numeric_limits<int64_t>::min();
        for (int order = 0; order < orders; ++order) {
            EXPECT_EQ(wal.order_has_cancel("O" + std::to_string(order)), has_cancel[order]) << which << ", order " << order;
        }
        for (const auto& cancel : cancels) {
            EXPECT_TRUE(wal.holds_command(cancel.first, the_whole_wal)) << which << ", cancel " << cancel.first;
            EXPECT_EQ(wal.refused_cancel_freed_its_order(cancel.first), freed_by.count(cancel.first) == 1) << which << ", cancel " << cancel.first;
        }
        ASSERT_NE(wal.record_of_commands(), nullptr);
        EXPECT_EQ(wal.record_of_commands()->size(), orders + cancels.size()) << which;
    };
    expect_the_record(*pair.wals_[0], "the leader");
    expect_the_record(*pair.wals_[1], "the follower");
    pair.crash(1);
    pair.start(1);
    pair.wals_[1]->start_building_record_of_commands();
    ASSERT_TRUE(record_of_commands_built(pair, 1));
    expect_the_record(*pair.wals_[1], "a record built again from the WAL");
}

TEST(ReplicatedWalTest, ANewLeaderNumbersItsRecordsAboveEveryRecordItHolds) {
    Pair pair("replicated_wal_new_leader");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));
    for (uint8_t marker = 0; marker < 5; ++marker) {
        static_cast<void>(pair.append(0, static_cast<uint8_t>(60 + marker)));
    }
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    const int64_t last = pair.wals_[0]->last_seq_no();

    pair.crash(0);
    ASSERT_TRUE(pair.step_until(1, ReplicaRole::leader));
    EXPECT_EQ(pair.wals_[1]->next_seq_no(), last + 1);
    EXPECT_EQ(pair.wals_[1]->committed_through(), last);
    EXPECT_EQ(pair.append(1, 70), last + 1);
}

TEST(ReplicatedWalTest, ARecordTheFollowerWroteButTheLeaderNeverSawAcknowledgedSurvivesAChangeOfLeader) {
    Pair pair("replicated_wal_unacknowledged");
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));

    // The follower writes the record, and its acknowledgement never reaches the leader, which dies.
    pair.held_[1] = true;
    const int64_t seq_no = pair.append(0, 80);
    ASSERT_EQ(pair.wals_[1]->last_seq_no(), seq_no);
    pair.crash(0);
    pair.held_[1] = false;

    ASSERT_TRUE(pair.step_until(1, ReplicaRole::leader));
    EXPECT_EQ(pair.wals_[1]->last_seq_no(), seq_no);
    EXPECT_EQ(pair.append(1, 90), seq_no + 1);

    // The old leader rejoins as follower and is brought up to date.
    pair.start(0);
    pair.connect();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::follower));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(1));
    EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1]));
}

// A leader cut off from its follower and from the arbiter states that the follower may not lead, and no
// voter echoes the statement. It dies; the follower takes over, as it may, because no voter holds the
// statement. When the old leader restarts it still holds its own statement, and it must take the new
// leader's newer one in its place and follow, rather than refusing the new leader for ever (BUG-0152).
TEST(ReplicatedWalTest, AFormerLeaderHoldingAStatementNoVoterEchoedFollowsTheLeaderThatTookOver) {
    ReportedEvents leader_events;
    Pair pair("replicated_wal_stale_statement");
    pair.test_events_[0] = &leader_events.channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));

    pair.arbiter_up_ = false;
    pair.disconnect();
    pair.deliver();
    ASSERT_FALSE(leader_events.links.peer_may_lead.empty());
    ASSERT_FALSE(leader_events.links.peer_may_lead.back());
    pair.crash(0);
    pair.arbiter_up_ = true;
    ASSERT_TRUE(pair.step_until(1, ReplicaRole::leader));

    pair.start(0);
    pair.connect();
    EXPECT_TRUE(pair.step_until(0, ReplicaRole::follower)) << "the old leader never agreed that the new one leads";
    ASSERT_TRUE(pair.step_until_follower_holds_everything(1));
    EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1]));
}

// Many runs of random events: records written, messages delayed, the connection lost and restored,
// instances crashing and restarting, the arbiter stopping and starting. After every change of leader,
// the new leader's WAL must hold every record any leader committed, with the same epoch and bytes; and
// once everything is restored, one instance must lead, the other must follow, and the two WALs must be
// the same.
// The randomised runs, with a rejoining follower's records read by the leader itself or sent through the
// catch-up.
void run_random_runs(bool with_catch_up_thread) {
    constexpr int runs = 20;
    constexpr int steps = 400;
    for (int run = 0; run < runs; ++run) {
        Pair pair(std::string(with_catch_up_thread ? "replicated_wal_random_catch_up_" : "replicated_wal_random_") + std::to_string(run), with_catch_up_thread);
        std::mt19937 random(static_cast<std::mt19937::result_type>(run + 1));
        const auto chance = [&random](double probability) { return std::uniform_real_distribution<double>(0.0, 1.0)(random) < probability; };
        pair.start_both();

        std::map<int64_t, std::pair<int32_t, std::vector<uint8_t>>> committed;
        int64_t seen_committed[2]{0, 0};
        ReplicaRole roles[2]{ReplicaRole::unknown, ReplicaRole::unknown};
        uint8_t marker = 0;

        for (int step = 0; step < steps; ++step) {
            for (int i = 0; i < 2; ++i) {
                if (pair.up_[i] && pair.wals_[i]->role() == ReplicaRole::leader && chance(0.5)) {
                    static_cast<void>(pair.append(i, marker++));
                }
            }
            if (chance(0.05)) {
                pair.held_[0] = !pair.held_[0];
            }
            if (chance(0.05)) {
                pair.held_[1] = !pair.held_[1];
            }
            if (chance(0.02)) {
                if (pair.peer_outboxes_[0].connected) {
                    pair.disconnect();
                } else {
                    pair.connect();
                }
            }
            if (chance(0.01)) {
                const int victim = chance(0.5) ? 0 : 1;
                if (pair.up_[victim] && pair.up_[1 - victim]) {
                    pair.crash(victim);
                }
            }
            for (int i = 0; i < 2; ++i) {
                if (!pair.up_[i] && chance(0.05)) {
                    pair.start(i);
                    pair.connect();
                }
            }
            if (chance(0.01)) {
                pair.arbiter_up_ = !pair.arbiter_up_;
            }
            pair.step();

            for (int i = 0; i < 2; ++i) {
                if (!pair.up_[i]) {
                    roles[i] = ReplicaRole::unknown;
                    seen_committed[i] = 0;
                    continue;
                }
                const ReplicaRole role = pair.wals_[i]->role();
                const auto records = read_wal(pair.directories_[i]);
                if (role == ReplicaRole::leader && roles[i] != ReplicaRole::leader) {
                    for (const auto& [seq_no, record] : committed) {
                        ASSERT_EQ(records.count(seq_no), 1U)
                            << "run " << run << " step " << step << ": instance " << i + 1 << " took the lead without committed record " << seq_no;
                        ASSERT_EQ(records.at(seq_no), record)
                            << "run " << run << " step " << step << ": instance " << i + 1 << " took the lead holding a different record " << seq_no;
                    }
                    seen_committed[i] = pair.wals_[i]->committed_through();
                }
                roles[i] = role;
                if (role == ReplicaRole::leader) {
                    for (int64_t seq_no = seen_committed[i] + 1; seq_no <= pair.events_[i].committed; ++seq_no) {
                        ASSERT_EQ(records.count(seq_no), 1U);
                        committed[seq_no] = records.at(seq_no);
                    }
                    seen_committed[i] = std::max(seen_committed[i], pair.events_[i].committed);
                }
            }
        }

        // Everything restored: both running, connected, nothing held, the arbiter up.
        for (int i = 0; i < 2; ++i) {
            pair.held_[i] = false;
            if (!pair.up_[i]) {
                pair.start(i);
            }
        }
        pair.arbiter_up_ = true;
        pair.disconnect();
        pair.connect();
        int leader = -1;
        for (int n = 0; n < 300 && leader < 0; ++n) {
            pair.step();
            for (int i = 0; i < 2; ++i) {
                if (pair.wals_[i]->role() == ReplicaRole::leader && pair.wals_[1 - i]->role() == ReplicaRole::follower) {
                    leader = i;
                }
            }
        }
        ASSERT_GE(leader, 0) << "run " << run << ": no instance led with the other following once everything was restored";
        ASSERT_TRUE(pair.step_until_follower_holds_everything(leader, 300)) << "run " << run;
        EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1])) << "run " << run << ": the two WALs differ";
        const auto final_records = read_wal(pair.directories_[leader]);
        for (const auto& [seq_no, record] : committed) {
            ASSERT_EQ(final_records.count(seq_no), 1U) << "run " << run << ": committed record " << seq_no << " is lost";
            EXPECT_EQ(final_records.at(seq_no), record) << "run " << run << ": committed record " << seq_no << " changed";
        }
    }
}

TEST(ReplicatedWalTest, InRandomRunsNoCommittedRecordIsLostAndTheTwoWalsEndTheSame) {
    run_random_runs(false);
}

TEST(ReplicatedWalTest, InRandomRunsWithTheCatchUpOnItsOwnThreadNoCommittedRecordIsLostAndTheTwoWalsEndTheSame) {
    run_random_runs(true);
}

// The leader has a rejoining follower's missing records sent through the catch-up, not read on its own
// thread, and then sends it each new record itself.
TEST(ReplicatedWalTest, ARejoiningFollowerIsSentWhatItLacksThroughTheCatchUpAndThenNewRecords) {
    ReportedEvents leader_events;
    Pair pair("replicated_wal_catch_up", true);
    pair.test_events_[0] = &leader_events.channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    pair.crash(1);
    for (int n = 0; n < 5; ++n) {
        pair.step();
    }
    for (uint8_t marker = 0; marker < 20; ++marker) {
        static_cast<void>(pair.append(0, marker));
    }
    pair.start(1);
    pair.connect();
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_GE(pair.catch_ups_[0].started, 1);
    EXPECT_NE(std::find(leader_events.links.wals_agree.begin(), leader_events.links.wals_agree.end(), WalSide::Leader), leader_events.links.wals_agree.end());
    ASSERT_FALSE(leader_events.links.handed_over_through.empty());
    EXPECT_EQ(leader_events.links.handed_over_through.back(), pair.wals_[0]->last_seq_no());
    static_cast<void>(pair.append(0, 99));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1]));
}

// New records do not wait for a follower that is still being caught up, or that has been handed over but
// has not yet acknowledged every record up to where it was: they would wait behind the whole catch-up
// (BUG-0155). Once it has, they wait for it again.
TEST(ReplicatedWalTest, NewRecordsDoNotWaitForAFollowerUntilItHasAcknowledgedThroughTheHandOver) {
    ReportedEvents leader_events;
    Pair pair("replicated_wal_hand_over_wait", true);
    pair.test_events_[0] = &leader_events.channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    pair.crash(1);
    for (int n = 0; n < 5; ++n) {
        pair.step();
    }
    for (uint8_t marker = 0; marker < 10; ++marker) {
        static_cast<void>(pair.append(0, marker));
    }
    const int started_before = pair.catch_ups_[0].started;
    pair.start(1);
    pair.connect();
    pair.deliver(); // the follower's request reaches the leader, which starts the catch-up
    ASSERT_EQ(pair.catch_ups_[0].started, started_before + 1);
    pair.held_[1] = true; // from here the follower's acknowledgements are held back
    pair.run_catch_ups(); // the follower is sent every record and handed over
    pair.deliver();
    ASSERT_FALSE(leader_events.links.handed_over_through.empty());

    EXPECT_FALSE(pair.wals_[0]->waits_for_follower());
    const int64_t seq_no = pair.append(0, 50);
    EXPECT_GE(pair.wals_[0]->committed_through(), seq_no) << "a new record waited for a follower that had not caught up";

    pair.held_[1] = false;
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_TRUE(pair.wals_[0]->waits_for_follower());
}

// A follower asks on each of its connections, so one request can arrive twice; the catch-up is started once.
TEST(ReplicatedWalTest, ARequestThatArrivesTwiceStartsTheCatchUpOnce) {
    Pair pair("replicated_wal_request_twice", true);
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    pair.crash(1);
    for (int n = 0; n < 5; ++n) {
        pair.step();
    }
    for (uint8_t marker = 0; marker < 10; ++marker) {
        static_cast<void>(pair.append(0, marker));
    }
    pair.start(1);
    pair.connect();
    const int started_before = pair.catch_ups_[0].started;
    LogPositionRequest request{};
    request.last_seq_no = pair.wals_[1]->last_seq_no();
    request.last_epoch = pair.wals_[1]->epoch();
    for (int copy = 0; copy < 2; ++copy) {
        const Encoded encoded = encode_message(request);
        EXPECT_TRUE(pair.wals_[0]->handle_message(ConnectionID{}, encoded.pdu_id, encoded.bytes.data(), encoded.bytes.size(), pair.now_));
    }
    EXPECT_EQ(pair.catch_ups_[0].started, started_before + 1);
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1]));
}

// A request from a different position while a catch-up is running stops it. The follower is answered only
// once the reading thread has confirmed it has stopped, so that every record it was still sending is
// queued before the answer; until then the follower is not answered, and asks again.
TEST(ReplicatedWalTest, ARequestFromANewPositionIsAnsweredOnlyAfterTheRunningCatchUpHasStopped) {
    Pair pair("replicated_wal_request_restart", true);
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    for (uint8_t marker = 0; marker < 5; ++marker) {
        static_cast<void>(pair.append(0, marker));
    }
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    pair.crash(1);
    for (int n = 0; n < 5; ++n) {
        pair.step();
    }
    for (uint8_t marker = 0; marker < 10; ++marker) {
        static_cast<void>(pair.append(0, marker));
    }
    pair.start(1);
    pair.connect();
    const int started_before = pair.catch_ups_[0].started;
    LogPositionRequest request{};
    request.last_seq_no = pair.wals_[1]->last_seq_no();
    request.last_epoch = pair.wals_[1]->epoch();
    ASSERT_GE(request.last_seq_no, 2);
    const auto send_request = [&pair](const LogPositionRequest& to_send) {
        const Encoded encoded = encode_message(to_send);
        EXPECT_TRUE(pair.wals_[0]->handle_message(ConnectionID{}, encoded.pdu_id, encoded.bytes.data(), encoded.bytes.size(), pair.now_));
    };
    send_request(request);
    ASSERT_EQ(pair.catch_ups_[0].started, started_before + 1);

    // From one record earlier: the running catch-up stops, and nothing new starts.
    request.last_seq_no -= 1;
    send_request(request);
    EXPECT_FALSE(pair.catch_ups_[0].pending);
    EXPECT_TRUE(pair.catch_ups_[0].stopping) << "the running catch-up was not told to stop";
    EXPECT_EQ(pair.catch_ups_[0].started, started_before + 1);

    // Asked again before the reading thread has confirmed: still not answered.
    send_request(request);
    EXPECT_EQ(pair.catch_ups_[0].started, started_before + 1);

    // Once it has confirmed, the request held back is answered at once, without the follower asking
    // again, and a new catch-up starts from it.
    pair.run_catch_ups();
    EXPECT_EQ(pair.catch_ups_[0].started, started_before + 2);
    EXPECT_EQ(pair.catch_ups_[0].after, request.last_seq_no);

    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1]));
}

// The application can judge its follower too far behind before any timeout does, as the sequencer does when its
// storage for orders waiting on the follower is full. The leader then stops waiting for the follower, says it may
// not lead, and waits for it again once it holds every record. Said while the follower is not waited for, it
// changes nothing.
TEST(ReplicatedWalTest, AFollowerTheApplicationJudgesTooFarBehindIsNotWaitedForUntilItHoldsEveryRecord) {
    RecordingTestEventLinks links;
    TestEventChannel channel(links, "test_component", 1, "TestThread");
    channel.on_connection_established(ConnectionID{3, std::string(TestEventChannel::service_name)});
    Pair pair("replicated_wal_judged_too_far_behind");
    pair.test_events_[0] = &channel;
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    ASSERT_TRUE(pair.step_until_follower_may_lead(0));
    links.running_alone.clear();
    links.peer_may_lead.clear();

    pair.held_[1] = true;
    const int64_t seq_no = pair.append(0, 80);
    ASSERT_TRUE(pair.wals_[0]->waits_for_follower());
    pair.wals_[0]->follower_too_far_behind("its storage for orders waiting on the follower is full", pair.now_);
    EXPECT_FALSE(pair.wals_[0]->waits_for_follower());
    EXPECT_EQ(pair.running_alone_gauge(0), 1.0);
    EXPECT_EQ(links.running_alone, std::vector<bool>{true});
    EXPECT_EQ(links.peer_may_lead, std::vector<bool>{false});
    for (int n = 0; n < 20 && pair.wals_[0]->committed_through() < seq_no; ++n) {
        pair.step();
    }
    EXPECT_GE(pair.wals_[0]->committed_through(), seq_no) << "the record waited for a follower judged too far behind";

    pair.wals_[0]->follower_too_far_behind("its storage for orders waiting on the follower is full", pair.now_);
    EXPECT_EQ(links.running_alone, std::vector<bool>{true}) << "said again while the follower is not waited for, it must change nothing";

    pair.held_[1] = false;
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    for (int n = 0; n < 20 && links.peer_may_lead.size() < 2; ++n) {
        pair.step();
    }
    EXPECT_EQ(links.running_alone, (std::vector<bool>{true, false}));
    EXPECT_EQ(links.peer_may_lead, (std::vector<bool>{false, true}));
    EXPECT_EQ(pair.running_alone_gauge(0), 0.0);
}

// A follower whose connection goes while it is being sent the records it lacks: the reading for it stops, and when
// it connects again it is caught up afresh.
TEST(ReplicatedWalTest, AFollowerLostWhileItIsBeingCaughtUpStopsTheCatchUp) {
    Pair pair("replicated_wal_lost_during_catch_up", true);
    pair.start_both();
    ASSERT_TRUE(pair.step_until(0, ReplicaRole::leader));
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    pair.crash(1);
    for (int n = 0; n < 5; ++n) {
        pair.step();
    }
    for (uint8_t marker = 0; marker < 10; ++marker) {
        static_cast<void>(pair.append(0, marker));
    }
    const int started_before = pair.catch_ups_[0].started;
    pair.start(1);
    pair.connect();
    pair.deliver(); // the follower's request reaches the leader, which starts the catch-up
    ASSERT_EQ(pair.catch_ups_[0].started, started_before + 1);
    ASSERT_TRUE(pair.catch_ups_[0].pending);

    pair.disconnect();
    EXPECT_FALSE(pair.catch_ups_[0].pending);
    EXPECT_TRUE(pair.catch_ups_[0].stopping) << "the catch-up went on reading for a follower that had gone";

    pair.step(); // the reading confirms that it has stopped
    pair.connect();
    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_GT(pair.catch_ups_[0].started, started_before + 1) << "the follower was not caught up afresh";
    EXPECT_EQ(read_wal(pair.directories_[0]), read_wal(pair.directories_[1]));
}

// A former leader can still be reading its WAL for its own follower when, following now, it learns that it must
// discard records the new leader does not hold. Cutting the WAL back under that reading would let it send records
// that are no longer there, so the discard waits until the reading has stopped, and then happens.
TEST(ReplicatedWalTest, RecordsToBeDiscardedAreKeptUntilTheWalIsNoLongerBeingReadForAFollower) {
    Pair pair("replicated_wal_discard_waits_for_reading", true);
    // As in ARejoiningFollowerDiscardsTheRecordsOfAnOlderLeadershipAndTakesItsLeaders: instance 2 holds records 4
    // and 5 from epoch 1, which the leader, instance 1, never had.
    {
        Wal first;
        Wal second;
        first.open(pair.directories_[0], segment_size);
        second.open(pair.directories_[1], segment_size);
        const uint8_t old_bytes[] = {1};
        const uint8_t new_bytes[] = {2};
        for (int64_t seq_no = 1; seq_no <= 3; ++seq_no) {
            first.append(seq_no, test_pdu_id, old_bytes, 1, 0, 1);
            second.append(seq_no, test_pdu_id, old_bytes, 1, 0, 1);
        }
        for (int64_t seq_no = 4; seq_no <= 5; ++seq_no) {
            second.append(seq_no, test_pdu_id, old_bytes, 1, 0, 1);
        }
        for (int64_t seq_no = 4; seq_no <= 6; ++seq_no) {
            first.append(seq_no, test_pdu_id, new_bytes, 1, 0, 2);
        }
    }
    pair.start_both();
    // Instance 2's reading for a follower is still going for as long as this test says so.
    for (int n = 0; n < 40; ++n) {
        pair.catch_ups_[1].stopping = true;
        pair.step();
    }
    ASSERT_EQ(pair.wals_[0]->role(), ReplicaRole::leader);
    EXPECT_TRUE(pair.events_[1].discarded_after_seq_nos.empty()) << "records were discarded while the WAL was being read for a follower";
    EXPECT_EQ(pair.wals_[1]->last_seq_no(), 5);

    ASSERT_TRUE(pair.step_until_follower_holds_everything(0));
    EXPECT_EQ(pair.events_[1].discarded_after_seq_nos, std::vector<int64_t>{3});
    EXPECT_EQ(read_wal(pair.directories_[1]), read_wal(pair.directories_[0]));
}

} // namespaces
