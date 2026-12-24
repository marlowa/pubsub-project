// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <tuple>
#include <utility>

#include <external_messaging/TestProducer.hpp>

#include <external_messaging/ExternalMessage.hpp>
#include <external_messaging/ProducerReport.hpp>
#include <external_messaging/ProducerReportSender.hpp>
#include <external_messaging/PublishOutcome.hpp>
#include <external_messaging/StoredTestMessage.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace external_messaging {

TestProducer::~TestProducer() {
    {
        const std::lock_guard<std::mutex> stopping_lock(system_.mutex_);
        stopping_ = true;
        static_cast<void>(start(Use::Nothing));
    }
    thread_.join();
}

TestProducer::TestProducer(TestMessagingSystem& system, ProducerReportSender sender, std::string producer_identity)
    : system_(system), sender_(sender), producer_identity_(std::move(producer_identity)) {
    thread_.start([this]() { run(); });
}

std::tuple<PublishOutcome, std::string> TestProducer::publish(const ExternalMessage& message) {
    const std::lock_guard<std::mutex> lock(system_.mutex_);
    if (use_ != Use::Publishing) {
        throw pubsub_itc_fw::PreconditionAssertion("TestProducer: a message was given to it when no producer had been started", __FILE__, __LINE__);
    }
    if (broken_) {
        return {PublishOutcome::ProducerBroken, "an earlier message failed, and the producer has not been started again"};
    }
    if (system_.refusal_.has_value()) {
        const PublishOutcome outcome = *system_.refusal_;
        system_.refusal_.reset();
        broken_ = outcome == PublishOutcome::ProducerBroken;
        return {outcome, "the test asked for this publish to be refused"};
    }
    StoredTestMessage copy;
    copy.producer_identity = producer_identity_;
    copy.topic = std::string(message.topic.name());
    copy.key = std::string(message.key);
    copy.payload.assign(message.payload, message.payload + message.payload_size);
    copy.schema_name = std::string(message.schema_name);
    copy.schema_version = message.schema_version;
    copy.trading_day = message.trading_day;
    copy.seq_no = message.seq_no;
    system_.given_.push_back(copy);
    waiting_.push_back(std::move(copy));
    system_.changed_.notify_all();
    return {PublishOutcome::Accepted, ""};
}

void TestProducer::request_last_stored_event(DeclaredTopic topic) {
    const std::lock_guard<std::mutex> lock(system_.mutex_);
    topics_asked_about_.emplace_back(topic.name());
    system_.changed_.notify_all();
}

int64_t TestProducer::start_producer() {
    const std::lock_guard<std::mutex> lock(system_.mutex_);
    return start(Use::Publishing);
}

int64_t TestProducer::only_read([[maybe_unused]] DeclaredTopic topic) {
    const std::lock_guard<std::mutex> lock(system_.mutex_);
    return start(Use::OnlyReading);
}

int64_t TestProducer::start(Use use) {
    if (use_ == Use::Publishing) {
        --system_.producers_;
    }
    use_ = use;
    if (use_ == Use::Publishing) {
        ++system_.producers_;
        system_.most_producers_at_once_ = std::max(system_.most_producers_at_once_, system_.producers_);
    }
    waiting_.clear();
    topics_asked_about_.clear();
    messages_stored_ = 0;
    messages_confirmed_ = 0;
    broken_ = false;
    // Each makes a connection of its own, and says so.
    connection_reported_ = false;
    ++producer_number_;
    system_.changed_.notify_all();
    return producer_number_;
}

void TestProducer::run() {
    std::unique_lock<std::mutex> lock(system_.mutex_);
    while (!stopping_) {
        Reports reports = take_reports();
        if (reports.empty()) {
            system_.changed_.wait(lock);
            continue;
        }
        // Sent without the mutex, so that the receiving thread is never kept waiting for it by this one.
        lock.unlock();
        for (std::unique_ptr<ProducerReport>& report : reports) {
            sender_.send(std::move(report));
        }
        lock.lock();
    }
}

TestProducer::Reports TestProducer::take_reports() {
    Reports reports;
    if (use_ == Use::Nothing) {
        return reports;
    }
    if (system_.connected_ != connection_reported_) {
        connection_reported_ = system_.connected_;
        reports.push_back(make_report(connection_reported_ ? ProducerReport::Kind::Connected : ProducerReport::Kind::Disconnected));
        if (!connection_reported_) {
            reports.back()->reason = "the test disconnected the producer";
        }
    }
    answer_requests(reports);
    if (system_.connected_) {
        store_waiting(reports);
    }
    return reports;
}

void TestProducer::answer_requests(Reports& reports) {
    for (const std::string& topic : topics_asked_about_) {
        if (!system_.connected_) {
            reports.push_back(make_report(ProducerReport::Kind::LastStoredEventUnknown));
            reports.back()->reason = "the test disconnected the producer";
            continue;
        }
        const auto last =
            std::find_if(system_.stored_.rbegin(), system_.stored_.rend(), [&topic](const StoredTestMessage& message) { return message.topic == topic; });
        if (last == system_.stored_.rend()) {
            reports.push_back(make_report(ProducerReport::Kind::NoEventStored));
            continue;
        }
        reports.push_back(make_report(ProducerReport::Kind::LastStoredEvent));
        reports.back()->trading_day = last->trading_day;
        reports.back()->seq_no = last->seq_no;
    }
    topics_asked_about_.clear();
}

void TestProducer::store_waiting(Reports& reports) {
    std::unique_ptr<ProducerReport> failure;
    bool stored_any = false;
    while (!waiting_.empty() && system_.handling_ != TestMessagingSystem::Handling::StoreNothing) {
        if (system_.message_to_fail_ == waiting_.front().seq_no) {
            system_.message_to_fail_.reset();
            failure = make_report(ProducerReport::Kind::Failed);
            failure->trading_day = waiting_.front().trading_day;
            failure->seq_no = waiting_.front().seq_no;
            failure->reason = "the test asked for this message to fail";
            broken_ = true;
            waiting_.clear();
            break;
        }
        last_stored_trading_day_ = waiting_.front().trading_day;
        last_stored_seq_no_ = waiting_.front().seq_no;
        system_.stored_.push_back(std::move(waiting_.front()));
        waiting_.pop_front();
        ++messages_stored_;
        stored_any = true;
    }
    if (stored_any) {
        system_.changed_.notify_all();
    }
    if (messages_confirmed_ < messages_stored_ && system_.handling_ == TestMessagingSystem::Handling::StoreAndConfirm) {
        messages_confirmed_ = messages_stored_;
        reports.push_back(make_report(ProducerReport::Kind::ConfirmedThrough));
        reports.back()->trading_day = last_stored_trading_day_;
        reports.back()->seq_no = last_stored_seq_no_;
        reports.back()->messages_confirmed = messages_confirmed_;
    }
    // After the confirmation, which is of messages given before the one that failed.
    if (failure != nullptr) {
        reports.push_back(std::move(failure));
    }
}

std::unique_ptr<ProducerReport> TestProducer::make_report(ProducerReport::Kind kind) const {
    auto report = std::make_unique<ProducerReport>();
    report->kind = kind;
    report->producer_number = producer_number_;
    return report;
}

} // namespaces
