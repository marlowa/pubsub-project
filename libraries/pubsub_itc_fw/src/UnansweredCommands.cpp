// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/UnansweredCommands.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PacedResend.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace pubsub_itc_fw {

UnansweredCommands::UnansweredCommands(size_t capacity_bytes, size_t capacity_commands, size_t limit, std::vector<std::string> destination_names,
                                       UnansweredCommandLinksInterface& links, QuillLogger& logger, std::string owner_name,
                                       std::function<std::chrono::steady_clock::time_point()> now)
    : store_(capacity_bytes, capacity_commands), links_(links), logger_(logger), owner_name_(std::move(owner_name)), now_(std::move(now)), limit_(limit) {
    if (limit < 2 || limit > capacity_commands) {
        throw PreconditionAssertion("UnansweredCommands: the limit on unanswered commands must be at least 2 and no more than the store holds", __FILE__,
                                    __LINE__);
    }
    if (destination_names.empty()) {
        throw PreconditionAssertion("UnansweredCommands: at least one destination must be named", __FILE__, __LINE__);
    }
    for (std::string& name : destination_names) {
        Destination destination;
        destination.name = std::move(name);
        destinations_.push_back(std::move(destination));
    }
    // Each instance makes one connection for answers at a time, and the instances are the destinations.
    answer_connections_not_yet_heard_.reserve(destinations_.size());
    PUBSUB_LOG(logger_, FwLogLevel::Info,
               "{}: keeping up to {} unanswered command(s) in {} MiB, to send again after a change of leader; new commands are not read while {} are "
               "unanswered",
               owner_name_, capacity_commands, capacity_bytes / (1024 * 1024), limit_);
}

UnansweredCommands::Kept UnansweredCommands::keep(std::string_view comp_id, std::string_view cl_ord_id, const uint8_t* envelope, size_t size) {
    const Kept kept = store_.keep(comp_id, cl_ord_id, envelope, size);
    if (kept == Kept::already_held) {
        return kept;
    }
    if (kept == Kept::full) {
        last_refused_at_ = now_();
        if (!full_) {
            full_ = true;
            refused_before_this_run_ = refused_because_full_;
            PUBSUB_LOG(logger_, FwLogLevel::Warning,
                       "{}: the store of unanswered commands is full with {} command(s) waiting -- the service is not answering, and new commands are "
                       "refused until it does. How many is said once a second passes with none refused",
                       owner_name_, store_.unanswered());
        }
        ++refused_because_full_;
        return kept;
    }
    end_refusals_after_a_quiet_interval();
    stop_or_read_again();
    return kept;
}

bool UnansweredCommands::answered(std::string_view comp_id, std::string_view cl_ord_id) {
    const bool held = store_.answered(comp_id, cl_ord_id);
    end_refusals_after_a_quiet_interval();
    stop_or_read_again();
    return held;
}

void UnansweredCommands::end_refusals_after_a_quiet_interval() {
    if (!full_ || now_() - last_refused_at_ < quiet_interval) {
        return;
    }
    full_ = false;
    PUBSUB_LOG(logger_, FwLogLevel::Info,
               "{}: no command has been refused for a second -- {} command(s) were refused while the store of unanswered commands was full, {} in all "
               "since this client started",
               owner_name_, refused_because_full_ - refused_before_this_run_, refused_because_full_);
}

size_t UnansweredCommands::drop_session(std::string_view comp_id) {
    const size_t dropped = store_.drop_session(comp_id);
    stop_or_read_again();
    return dropped;
}

void UnansweredCommands::stop_or_read_again() {
    const size_t unanswered = store_.unanswered();
    most_unanswered_ = std::max(most_unanswered_, unanswered);
    if (!reading_stopped_ && unanswered >= limit_) {
        reading_stopped_ = true;
        ++times_reading_stopped_;
        // At Debug: under a flood of commands this happens many times a second, and the client says so in its own way.
        PUBSUB_LOG(logger_, FwLogLevel::Debug, "{}: {} command(s) unanswered -- new commands are not read until half that many are", owner_name_, unanswered);
        links_.stop_reading_commands();
    } else if (reading_stopped_ && unanswered <= limit_ / 2) {
        reading_stopped_ = false;
        PUBSUB_LOG(logger_, FwLogLevel::Debug, "{}: {} command(s) unanswered -- new commands are read again", owner_name_, unanswered);
        links_.read_commands_again();
    }
}

void UnansweredCommands::on_new_leader(int32_t epoch, bool first_leader_seen) {
    // Every copy is sent again here, so a connection for answers not yet heard on needs nothing sent again when the new
    // leader says it leads on it.
    answer_connections_not_yet_heard_.clear();
    if (first_leader_seen && store_.unanswered() == 0) {
        return;
    }
    // To every destination: the new leader may be any of them, and only it acts on the commands.
    start_resends(std::vector<bool>(destinations_.size(), true));
    PUBSUB_LOG(logger_, FwLogLevel::Info,
               "{}: a new leader at epoch {} -- sending again {} command(s) still unanswered, each marked as sent again, {} at a time", owner_name_, epoch,
               snapshot_.count(), PacedResend::batch_size);
}

void UnansweredCommands::on_answer_connection_established(const ConnectionID& connection) {
    answer_connections_not_yet_heard_.push_back(connection);
}

bool UnansweredCommands::forget_answer_connection(const ConnectionID& connection) {
    const auto found = std::find(answer_connections_not_yet_heard_.begin(), answer_connections_not_yet_heard_.end(), connection);
    if (found == answer_connections_not_yet_heard_.end()) {
        return false;
    }
    answer_connections_not_yet_heard_.erase(found);
    return true;
}

void UnansweredCommands::on_answer_connection_lost(const ConnectionID& connection) {
    static_cast<void>(forget_answer_connection(connection));
}

void UnansweredCommands::on_leader_heard(const ConnectionID& connection) {
    if (!forget_answer_connection(connection) || store_.unanswered() == 0) {
        return;
    }
    start_resends(std::vector<bool>(destinations_.size(), true));
    PUBSUB_LOG(logger_, FwLogLevel::Info,
               "{}: the leader's connection for answers is made -- sending again {} command(s) still unanswered, each marked as sent again, {} at a time, "
               "so that any whose answer was dropped while it was down is answered from the WAL",
               owner_name_, snapshot_.count(), PacedResend::batch_size);
}

void UnansweredCommands::on_connection_established(size_t destination, const ConnectionID& connection) {
    if (destination >= destinations_.size()) {
        throw PreconditionAssertion("UnansweredCommands: no such destination", __FILE__, __LINE__);
    }
    Destination& established = destinations_[destination];
    established.connection = connection;
    if (!established.connected_before) {
        established.connected_before = true;
        return;
    }
    // The connection replaces one that was closed, and the commands waiting to be sent on that one were discarded
    // with it (docs/bug_list.md, BUG-0118).
    std::vector<bool> wanted(destinations_.size(), false);
    wanted[destination] = true;
    start_resends(wanted);
    PUBSUB_LOG(logger_, FwLogLevel::Info,
               "{}: the {} connection {} is established again -- sending again on it {} command(s) still unanswered, each marked as sent again, {} at a time",
               owner_name_, established.name, connection.get_value(), snapshot_.count(), PacedResend::batch_size);
}

void UnansweredCommands::on_connection_lost(size_t destination) {
    if (destination >= destinations_.size()) {
        throw PreconditionAssertion("UnansweredCommands: no such destination", __FILE__, __LINE__);
    }
    Destination& lost = destinations_[destination];
    lost.connection = ConnectionID{};
    lost.resend.abandon();
}

bool UnansweredCommands::on_connection_writable(const ConnectionID& connection) {
    for (Destination& destination : destinations_) {
        if (destination.connection == connection && destination.connection.get_value() != 0 && destination.resend.active()) {
            continue_resend(destination);
            return true;
        }
    }
    return false;
}

void UnansweredCommands::start_resends(const std::vector<bool>& wanted) {
    // A resend still going is started again on the new copy, because its place in the old copy means nothing in the
    // new one. Commands it had already sent are sent again; the leader finds each in its WAL and does not sequence it
    // twice. A destination never connected has nothing to send on.
    std::vector<bool> sending(destinations_.size(), false);
    for (size_t index = 0; index < destinations_.size(); ++index) {
        sending[index] = (wanted[index] || destinations_[index].resend.active()) && destinations_[index].connection.get_value() != 0;
    }
    snapshot_.take(store_);
    for (Destination& destination : destinations_) {
        destination.resend.abandon();
    }
    for (size_t index = 0; index < destinations_.size(); ++index) {
        if (sending[index]) {
            destinations_[index].resend.start(snapshot_.count());
            continue_resend(destinations_[index]);
        }
    }
}

void UnansweredCommands::continue_resend(Destination& destination) {
    const bool more = destination.resend.send_next_batch([this, &destination](size_t index) {
        const auto [bytes, size] = snapshot_.command(index);
        links_.send_again(destination.connection, bytes, size);
    });
    if (more) {
        links_.request_writable_notification(destination.connection);
        return;
    }
    PUBSUB_LOG(logger_, FwLogLevel::Info, "{}: finished sending again {} unanswered command(s) to the {}", owner_name_, destination.resend.sent(),
               destination.name);
}

} // namespaces
