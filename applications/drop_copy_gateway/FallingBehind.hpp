#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>

namespace drop_copy_gateway {

/**
 * @brief Decides when a drop copy session has fallen too far behind the publisher, and when it has caught up again, so
 *        that the service writes one record when a session goes over its limit and one when it comes back under, not
 *        one for each page (docs/venue/drop_copy.md, section 7).
 *
 * How far behind a session is is the newest record number in the publisher's WAL, as the last page said, less the last
 * record the session has looked at. It counts records of every topic, so a session that is up to date can be a record
 * or two behind while an order waits for its report; the limit is meant to be far larger than that.
 */
class FallingBehind {
  public:
    /// What the latest figure changed.
    enum class Change : uint8_t {
        /// Nothing to report: the session is on the same side of the limit as before.
        None,
        /// The session has gone over the limit.
        FellBehind,
        /// The session was over the limit and is now at or under it.
        CaughtUp
    };

    /// @param[in] limit_records How many records behind a session may be before it is reported.
    explicit FallingBehind(int64_t limit_records) : limit_records_(limit_records) {}

    /**
     * @brief Takes the latest figure for the session.
     *
     * @param[in] publisher_newest The newest record number in the publisher's WAL, as the last page said.
     * @param[in] looked_at        The last record the session has looked at.
     * @return what the figure changed.
     */
    Change note(int64_t publisher_newest, int64_t looked_at) {
        records_behind_ = publisher_newest > looked_at ? publisher_newest - looked_at : 0;
        if (!over_limit_ && records_behind_ > limit_records_) {
            over_limit_ = true;
            return Change::FellBehind;
        }
        if (over_limit_ && records_behind_ <= limit_records_) {
            over_limit_ = false;
            return Change::CaughtUp;
        }
        return Change::None;
    }

    /// Forgets whether the session was over the limit, for a session whose client has gone: it is reported afresh if it
    /// logs on again still behind.
    void reset() {
        over_limit_ = false;
        records_behind_ = 0;
    }

    /// How many records behind the session was at the last figure.
    [[nodiscard]] int64_t records_behind() const {
        return records_behind_;
    }

    [[nodiscard]] int64_t limit_records() const {
        return limit_records_;
    }

  private:
    int64_t limit_records_;
    int64_t records_behind_{0};
    bool over_limit_{false};
};

} // namespaces
