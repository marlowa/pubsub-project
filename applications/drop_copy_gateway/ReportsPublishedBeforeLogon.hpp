#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <optional>

namespace drop_copy_gateway {

/**
 * @brief Decides which copies sent to a drop copy session after it logs on are marked PossResend (97) = Y, because the
 *        client may already have been sent them (docs/venue/drop_copy.md, section 4.3).
 *
 * There are two instances of the drop copy gateway, each keeping in its own files which reports it has sent each
 * session. A session can log on to either. An instance cannot know what the other sent, so every report that was
 * already published when the session logged on, and that this instance now sends for the first time, may have been
 * sent by the other: each is marked. Reports published after the logon cannot have been sent by anybody, and are not.
 *
 * The logon starts the session's subscription to the publishers' topic, and the publisher that leads accepts it with a
 * TopicSubscribeAck saying the newest record in its WAL at that moment. Every record numbered at or below that was
 * published before the subscription was accepted, so before or soon after the logon, and is marked. A record published
 * between the logon and the acknowledgement is marked too. That is harmless, because the mark only says that the client
 * may have the report already. Until the acknowledgement has come, every record is marked, so that a report published
 * before the logon is never sent unmarked.
 */
class ReportsPublishedBeforeLogon {
  public:
    /// The session has just logged on: the boundary is unknown until its subscription is accepted.
    void start() {
        newest_at_logon_.reset();
    }

    /**
     * @brief The publisher has accepted the session's subscription, its WAL then holding records up to @p
     *        publisher_newest. Only the first acceptance after start() counts: a later one, from a publisher that
     *        took the lead while the session stayed logged on, says nothing about the logon.
     */
    void note_subscribed(int64_t publisher_newest) {
        if (!newest_at_logon_.has_value()) {
            newest_at_logon_ = publisher_newest;
        }
    }

    /// Whether the record numbered @p record_seq_no may have been published before the session logged on, and so its
    /// copy is to be marked PossResend.
    [[nodiscard]] bool published_before_logon(int64_t record_seq_no) const {
        return !newest_at_logon_.has_value() || record_seq_no <= *newest_at_logon_;
    }

  private:
    // The newest record number the publisher held when it accepted the session's subscription; empty until then.
    std::optional<int64_t> newest_at_logon_;
};

} // namespaces
