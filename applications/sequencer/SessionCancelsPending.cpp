// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "SessionCancelsPending.hpp"

#include <cstdint>
#include <iterator>
#include <utility>
#include <vector>

#include <SessionIdentity.hpp>

namespace sequencer {

namespace {
constexpr int64_t nanoseconds_per_second = 1'000'000'000;
} // namespaces

void SessionCancelsPending::ended(const fix_common::SessionIdentity& identity, int64_t seq_no, int64_t ended_at_ns, int32_t grace_period_seconds) {
    if (waiting_.count(identity) != 0) {
        return;
    }
    const int64_t grace_ns = static_cast<int64_t>(grace_period_seconds > 0 ? grace_period_seconds : 0) * nanoseconds_per_second;
    waiting_[identity] = Wait{seq_no, ended_at_ns + grace_ns};
}

void SessionCancelsPending::withdrawn(const fix_common::SessionIdentity& identity) {
    waiting_.erase(identity);
}

void SessionCancelsPending::cancel_written(const fix_common::SessionIdentity& identity, const CancelCommand& command) {
    Cancel cancel;
    cancel.identity = identity;
    cancel.latest = command;
    const auto latest = latest_commands_.find(identity);
    if (latest != latest_commands_.end()) {
        const auto before = cancels_.find(latest->second);
        if (!command.is_first() && before->second.latest.orders_placed_through == command.orders_placed_through) {
            cancel.earlier = std::move(before->second.earlier);
            cancel.earlier.push_back(before->first);
        }
        // Where the command is the first of a new cancel, that cancel covers every order the old one would have cancelled.
        forget(before);
    }
    latest_commands_[identity] = command.seq_no;
    cancels_.emplace(command.seq_no, std::move(cancel));
    if (command.is_first()) {
        waiting_.erase(identity);
        ended_[identity] = command.seq_no;
    }
}

void SessionCancelsPending::report_written(int64_t produced_by_seq_no) {
    // Empty except while a session's orders are being cancelled, so that a report of an ordinary order costs one comparison.
    for (auto cancel = cancels_.begin(); cancel != cancels_.end() && cancel->first <= produced_by_seq_no;) {
        if (cancel->first == produced_by_seq_no) {
            ++cancel->second.reports;
            if (cancel->second.reports == cancel->second.latest.most_orders) {
                ++next_commands_due_;
            }
            return;
        }
        cancel = cancel->second.needs_another() ? std::next(cancel) : forget(cancel);
    }
}

std::vector<SessionCancelsPending::NextCommand> SessionCancelsPending::next_commands() const {
    std::vector<NextCommand> due;
    due.reserve(next_commands_due_);
    for (const auto& [seq_no, cancel] : cancels_) {
        if (cancel.needs_another()) {
            due.push_back(NextCommand{cancel.identity, cancel.latest.orders_placed_through});
        }
    }
    return due;
}

SessionCancelsPending::Cancels::iterator SessionCancelsPending::forget(Cancels::iterator cancel) {
    if (cancel->second.needs_another()) {
        --next_commands_due_;
    }
    latest_commands_.erase(cancel->second.identity);
    return cancels_.erase(cancel);
}

void SessionCancelsPending::bound_again(const fix_common::SessionIdentity& identity) {
    ended_.erase(identity);
}

bool SessionCancelsPending::has_ended(const fix_common::SessionIdentity& identity) const {
    return ended_.count(identity) != 0;
}

bool SessionCancelsPending::pending(const fix_common::SessionIdentity& identity) const {
    return waiting_.count(identity) != 0;
}

void SessionCancelsPending::discard_after(int64_t seq_no) {
    for (auto it = waiting_.begin(); it != waiting_.end();) {
        if (it->second.seq_no > seq_no) {
            it = waiting_.erase(it);
        } else {
            ++it;
        }
    }
    std::vector<Cancel> went_back;
    for (auto cancel = cancels_.upper_bound(seq_no); cancel != cancels_.end();) {
        Cancel before = cancel->second;
        cancel = forget(cancel);
        while (!before.earlier.empty() && before.latest.seq_no > seq_no) {
            before.latest.seq_no = before.earlier.back();
            before.earlier.pop_back();
        }
        if (before.latest.seq_no <= seq_no) {
            before.reports = before.latest.most_orders;
            went_back.push_back(std::move(before));
        }
    }
    for (Cancel& cancel : went_back) {
        ++next_commands_due_;
        latest_commands_[cancel.identity] = cancel.latest.seq_no;
        cancels_.emplace(cancel.latest.seq_no, std::move(cancel));
    }
    for (auto it = ended_.begin(); it != ended_.end();) {
        if (it->second > seq_no) {
            it = ended_.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespaces
