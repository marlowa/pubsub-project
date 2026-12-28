#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "SessionIdentity.hpp"

namespace sequencer {

/**
 * @brief Which members are being sent their reports from the WAL, and when each has caught up and can be sent them live
 *        (docs/availability/pacing_each_members_reports.md, section 6).
 *
 * A member that is behind is sent its reports from the WAL in rounds, each a range of records. A report produced meanwhile
 * is passed over: only its record number is kept, and the next round sends it. When few were passed over during a round,
 * the next is the last: the reports produced during it are held, and are sent live after it. If too many are held, they
 * are given up, being in the WAL, and another round follows. No round goes past the last record the follower holds.
 *
 * One thread, the sequencer's, calls every member function.
 */
class MembersSentFromTheWal {
  public:
    /// The most reports passed over in one round for the next to be the last, and the most held during a last round.
    static constexpr int64_t few_enough_to_hold = 1024;

    /// The records a round sends the member's reports from: those after @p after, up to and including @p through.
    struct Round {
        int64_t after{0};
        int64_t through{0};
    };

    /// What is done with a report produced for a member.
    enum class Disposition : int8_t {
        SendLive,          ///< The member is not behind.
        PassOver,          ///< A round has sent it, or will.
        Hold,              ///< It is sent live after the last round.
        GiveUpHeldAndPass, ///< Too many are held: those held are discarded, and it is passed over with them.
    };

    /// The member is behind from now on: nothing is sent to it live.
    void start(const fix_common::SessionIdentity& identity) {
        members_[identity] = Member{};
    }

    /// The first round, which sends every report up to @p through, starts for the member. A report as new as @p newest may have
    /// been produced for it already, so further rounds go at least that far.
    void first_round(const fix_common::SessionIdentity& identity, int64_t through, int64_t newest) {
        Member member{};
        member.through = through;
        member.newest = newest;
        members_[identity] = member;
    }

    [[nodiscard]] bool contains(const fix_common::SessionIdentity& identity) const {
        return !members_.empty() && members_.find(identity) != members_.end();
    }

    /// Decides what is done with a report for the member, whose record in the WAL is @p log_seq_no.
    [[nodiscard]] Disposition report_produced(const fix_common::SessionIdentity& identity, int64_t log_seq_no) {
        const auto found = members_.find(identity);
        if (found == members_.end()) {
            return Disposition::SendLive;
        }
        Member& member = found->second;
        if (log_seq_no <= member.through) {
            return Disposition::PassOver;
        }
        if (member.last_round && member.count < few_enough_to_hold) {
            ++member.count;
            member.newest = std::max(member.newest, log_seq_no);
            return Disposition::Hold;
        }
        const bool gives_up = member.last_round;
        member.last_round = false;
        ++member.count;
        member.newest = std::max(member.newest, log_seq_no);
        return gives_up ? Disposition::GiveUpHeldAndPass : Disposition::PassOver;
    }

    /// Every member in its last round. The room for held reports is full, so none of them holds any longer: what each
    /// held is passed over, and the caller discards it.
    [[nodiscard]] std::vector<fix_common::SessionIdentity> give_up_every_last_round() {
        std::vector<fix_common::SessionIdentity> given_up;
        for (auto& [identity, member] : members_) {
            if (member.last_round) {
                member.last_round = false;
                given_up.push_back(identity);
            }
        }
        return given_up;
    }

    /// What follows a round that has been sent.
    enum class Next : int8_t {
        CaughtUp,           ///< The member is no longer behind: the reports held for it are to be sent.
        AnotherRound,       ///< The records of the round are given with it.
        WaitForTheFollower, ///< The follower does not yet hold the next report: ask again once it has confirmed more.
        NotBehind,          ///< The member has gone.
    };
    struct AfterRound {
        Next next{Next::NotBehind};
        Round round{};
    };

    /// The round under way has been sent. The follower holds every record up to @p confirmed, and no round goes past it.
    [[nodiscard]] AfterRound round_sent(const fix_common::SessionIdentity& identity, int64_t confirmed) {
        const auto found = members_.find(identity);
        if (found == members_.end()) {
            return AfterRound{};
        }
        Member& member = found->second;
        if (member.last_round || member.newest <= member.through) {
            members_.erase(found);
            return AfterRound{Next::CaughtUp, Round{}};
        }
        if (confirmed <= member.through) {
            member.waiting = true;
            any_waiting_ = true;
            return AfterRound{Next::WaitForTheFollower, Round{}};
        }
        const Round next{member.through, std::min(member.newest, confirmed)};
        if (next.through == member.newest) {
            member.last_round = member.count <= few_enough_to_hold;
            member.count = 0;
        }
        member.through = next.through;
        return AfterRound{Next::AnotherRound, next};
    }

    /// Whether any member may be waiting for the follower. Asked for each confirmation.
    [[nodiscard]] bool any_waiting() const {
        return any_waiting_;
    }

    /// The members waiting for the follower, which wait no longer: round_sent is to be asked again for each.
    [[nodiscard]] std::vector<fix_common::SessionIdentity> take_waiting() {
        std::vector<fix_common::SessionIdentity> waiting;
        for (auto& [identity, member] : members_) {
            if (member.waiting) {
                member.waiting = false;
                waiting.push_back(identity);
            }
        }
        any_waiting_ = false;
        return waiting;
    }

    /// The member has gone. @return Whether it was behind.
    bool stop(const fix_common::SessionIdentity& identity) {
        return members_.erase(identity) != 0;
    }

    void stop_all() {
        members_.clear();
        any_waiting_ = false;
    }

  private:
    struct Member {
        /// The last record the round under way, or the one before it, sends.
        int64_t through{0};
        /// The newest report passed over or held, and how many there have been since the round started.
        int64_t newest{0};
        int64_t count{0};
        /// Whether the round under way is the last, so that the reports produced during it are held.
        bool last_round{false};
        /// Whether the next round waits for the follower to confirm more records.
        bool waiting{false};
    };

    std::unordered_map<fix_common::SessionIdentity, Member, fix_common::SessionIdentityHash> members_;
    bool any_waiting_{false};
};

} // namespaces
