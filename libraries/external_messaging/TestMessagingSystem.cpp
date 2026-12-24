// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include <external_messaging/TestMessagingSystem.hpp>

#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/StoredTestMessage.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace external_messaging {

void TestMessagingSystem::set_handling(Handling handling) {
    const std::lock_guard<std::mutex> lock(mutex_);
    handling_ = handling;
    changed_.notify_all();
}

void TestMessagingSystem::fail_message(int64_t seq_no) {
    const std::lock_guard<std::mutex> lock(mutex_);
    message_to_fail_ = seq_no;
}

void TestMessagingSystem::refuse_next_publish(PublishOutcome outcome) {
    if (outcome == PublishOutcome::Accepted) {
        throw pubsub_itc_fw::PreconditionAssertion("TestMessagingSystem::refuse_next_publish: Accepted is not a refusal", __FILE__, __LINE__);
    }
    const std::lock_guard<std::mutex> lock(mutex_);
    refusal_ = outcome;
}

void TestMessagingSystem::disconnect() {
    const std::lock_guard<std::mutex> lock(mutex_);
    connected_ = false;
    changed_.notify_all();
}

void TestMessagingSystem::connect() {
    const std::lock_guard<std::mutex> lock(mutex_);
    connected_ = true;
    changed_.notify_all();
}

void TestMessagingSystem::add_stored(StoredTestMessage message) {
    const std::lock_guard<std::mutex> lock(mutex_);
    stored_.push_back(std::move(message));
    changed_.notify_all();
}

std::vector<StoredTestMessage> TestMessagingSystem::given() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return given_;
}

std::vector<StoredTestMessage> TestMessagingSystem::stored() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return stored_;
}

int TestMessagingSystem::producers() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return producers_;
}

int TestMessagingSystem::most_producers_at_once() const {
    const std::lock_guard<std::mutex> lock(mutex_);
    return most_producers_at_once_;
}

bool TestMessagingSystem::wait_until_stored(size_t count, std::chrono::milliseconds timeout) const {
    std::unique_lock<std::mutex> lock(mutex_);
    return changed_.wait_for(lock, timeout, [this, count]() { return stored_.size() >= count; });
}

} // namespaces
