// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/TestEventChannel.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <test_events.hpp>

namespace pubsub_itc_fw {

TestEventChannel::TestEventChannel(TestEventLinksInterface& links, std::string component, int64_t instance, std::string thread)
    : links_(links), to_the_test_(*this, std::move(component), instance, std::move(thread)) {}

bool TestEventChannel::on_connection_established(const ConnectionID& connection) {
    if (connection.service_name() != service_name) {
        open_.push_back(connection);
        if (connected()) {
            connection_changed(connection, ConnectionChange::Made, {});
        } else {
            made_before_the_test_.push_back(connection);
        }
        return false;
    }
    connection_ = connection;
    to_the_test_.connected();
    for (const ConnectionID& earlier : made_before_the_test_) {
        connection_changed(earlier, ConnectionChange::Made, {});
    }
    made_before_the_test_.clear();
    return true;
}

bool TestEventChannel::on_connection_lost(const ConnectionID& lost, std::string_view reason) {
    // The connection as it was when made, which names its service; the framework's lost connection names only its id.
    ConnectionID connection = lost;
    for (auto it = open_.begin(); it != open_.end(); ++it) {
        if (*it == lost) {
            connection = *it;
            open_.erase(it);
            break;
        }
    }
    if (!connected()) {
        for (auto it = made_before_the_test_.begin(); it != made_before_the_test_.end(); ++it) {
            if (*it == connection) {
                made_before_the_test_.erase(it);
                break;
            }
        }
        return false;
    }
    if (connection != connection_) {
        connection_changed(connection, ConnectionChange::Lost, reason);
        return false;
    }
    to_the_test_.disconnected();
    return true;
}

bool TestEventChannel::on_framework_pdu_message(const EventMessage& message) {
    if (!connected() || message.connection_id() != connection_) {
        return false;
    }
    // Nothing else is sent to a component on this connection than the test's checkpoint requests.
    to_the_test_.received(message.pdu_id(), message.payload(), static_cast<size_t>(message.payload_size()));
    return true;
}

void TestEventChannel::role_changed(std::string_view owner, int64_t instance, LeadershipRole from, LeadershipRole to, int32_t epoch) {
    if (!connected()) {
        return;
    }
    RoleChanged event{};
    event.owner = owner;
    event.instance = instance;
    event.from_role = from;
    event.to_role = to;
    event.epoch = epoch;
    send(RoleChanged::message_pdu_id, event);
}

void TestEventChannel::lease_changed(std::string_view owner, int64_t instance, LeaseChange change, Voter granted_by, int32_t epoch) {
    if (!connected()) {
        return;
    }
    LeaseChanged event{};
    event.owner = owner;
    event.instance = instance;
    event.change = change;
    event.granted_by = granted_by;
    event.epoch = epoch;
    send(LeaseChanged::message_pdu_id, event);
}

void TestEventChannel::lease_granted_to(int32_t pair_id, int64_t instance, int32_t epoch) {
    if (!connected()) {
        return;
    }
    LeaseGrantedTo event{};
    event.pair_id = pair_id;
    event.instance = instance;
    event.epoch = epoch;
    send(LeaseGrantedTo::message_pdu_id, event);
}

void TestEventChannel::lease_refused_to(int32_t pair_id, int64_t instance, int32_t epoch, std::string_view reason) {
    if (!connected()) {
        return;
    }
    LeaseRefusedTo event{};
    event.pair_id = pair_id;
    event.instance = instance;
    event.epoch = epoch;
    event.reason = reason;
    send(LeaseRefusedTo::message_pdu_id, event);
}

void TestEventChannel::connection_changed(const ConnectionID& connection, ConnectionChange change, std::string_view reason) {
    if (!connected()) {
        return;
    }
    ConnectionChanged event{};
    event.service = connection.service_name();
    event.connection = connection.get_value();
    event.made = change == ConnectionChange::Made;
    event.reason = reason;
    send(ConnectionChanged::message_pdu_id, event);
}

} // namespaces
