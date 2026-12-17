#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <atomic>
#include <chrono>
#include <cstddef>

#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/ComponentLeaseVoters.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/LeaseVoter.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/tests_common/TestConfigurations.hpp>

#include <lease_messages.hpp>

namespace order_activity_recorder {

/// Stands in for the arbiters: it votes on which recorder leads, by the rules an active arbiter votes by, and goes silent when a test
/// asks it to.
class ArbiterStandInThread : public pubsub_itc_fw::ApplicationThread {
  public:
    ArbiterStandInThread(ConstructorToken token, pubsub_itc_fw::QuillLogger& logger, pubsub_itc_fw::Reactor& reactor, std::chrono::milliseconds lease_period)
        : ApplicationThread(token, logger, reactor, "ArbiterStandIn", pubsub_itc_fw::ThreadID{2}, pubsub_itc_fw::tests_common::make_queue_config(),
                            pubsub_itc_fw::tests_common::make_allocator_config("ArbiterPool"), pubsub_itc_fw::ApplicationThreadConfiguration{})
        , voters_(lease_period) {}

    std::atomic<bool> answering{true};

  protected:
    void on_app_ready_event() override {
        voters_.became_active(std::chrono::steady_clock::now());
    }

    void on_framework_pdu_message(const pubsub_itc_fw::EventMessage& message) override {
        pubsub_itc_fw::BumpAllocator arena(nullptr, 0);
        size_t consumed = 0;
        size_t arena_needed = 0;
        pubsub_itc_fw::LeaseRequestView request{};
        if (answering.load(std::memory_order_acquire) && message.pdu_id() == pubsub_itc_fw::LeaseRequest::message_pdu_id &&
            pubsub_itc_fw::decode(request, message.payload(), static_cast<size_t>(message.payload_size()), consumed, arena, arena_needed)) {
            answer(message.connection_id(), request);
        }
        release_pdu_payload(message);
    }

    void on_itc_message([[maybe_unused]] const pubsub_itc_fw::EventMessage& message) override {}

  private:
    static constexpr int64_t voter_id = 3;

    void answer(const pubsub_itc_fw::ConnectionID& connection, const pubsub_itc_fw::LeaseRequestView& request) {
        const pubsub_itc_fw::LeaseVoter::Answer decision =
            voters_.consider(request.pair_id, request.candidate_instance_id, request.epoch, std::chrono::steady_clock::now());
        if (decision.verdict == pubsub_itc_fw::LeaseVoter::Verdict::Granted) {
            pubsub_itc_fw::LeaseGrant grant{};
            grant.voter_instance_id = voter_id;
            grant.pair_id = request.pair_id;
            grant.epoch = request.epoch;
            grant.request_id = request.request_id;
            send_pdu(connection, pubsub_itc_fw::LeaseGrant::message_pdu_id, 0, grant);
            return;
        }
        pubsub_itc_fw::LeaseRefusal refusal{};
        refusal.voter_instance_id = voter_id;
        refusal.pair_id = request.pair_id;
        refusal.highest_epoch = decision.highest_epoch;
        refusal.request_id = request.request_id;
        refusal.reason = decision.verdict == pubsub_itc_fw::LeaseVoter::Verdict::RefusedEpochBehind ? pubsub_itc_fw::LeaseRefusalReason::epoch_behind
                                                                                                    : pubsub_itc_fw::LeaseRefusalReason::promised_elsewhere;
        send_pdu(connection, pubsub_itc_fw::LeaseRefusal::message_pdu_id, 0, refusal);
    }

    pubsub_itc_fw::ComponentLeaseVoters voters_;
};

} // namespaces
