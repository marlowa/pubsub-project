#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstddef>
#include <cstdint>

namespace fix_session {

/**
 * @brief Works out which bytes of a raw-bytes event a FIX session's reader has not yet seen.
 *
 * The reactor keeps each raw-bytes connection's bytes in a buffer, and each event hands the reading thread every byte
 * not yet committed, starting at the buffer's tail. The thread commits the bytes it has parsed with commit_raw_bytes(),
 * but the reactor applies a commit some time later, so an event can begin with bytes the thread has already parsed and
 * asked to commit. Telling new bytes from those by whether the tail moved would parse bytes twice, because the tail
 * moves one commit at a time.
 *
 * So the reader counts in absolute positions in the connection's stream instead: the furthest byte any event has shown
 * it, and how many bytes it has asked to commit in all. The new bytes of an event are the ones between the two.
 */
class InboundByteCursor {
  public:
    /// The new bytes of one event.
    struct NewBytes {
        /// The first new byte, inside the event's payload.
        const uint8_t* data{nullptr};
        /// How many new bytes there are; 0 when the event brought nothing new.
        size_t size{0};
        /// True when the event's positions contradict what has been committed, which is a defect: the caller
        /// disconnects the session rather than parse bytes from the wrong place.
        bool inconsistent{false};
    };

    /**
     * @brief The new bytes of an event.
     *
     * @param[in] payload       The event's payload: the bytes from the buffer's tail.
     * @param[in] available     How many bytes the payload holds.
     * @param[in] tail_position The tail's absolute position in the stream when the event was made.
     */
    [[nodiscard]] NewBytes on_event(const uint8_t* payload, size_t available, int64_t tail_position) {
        const int64_t event_head = tail_position + static_cast<int64_t>(available);
        if (event_head > head_seen_) {
            head_seen_ = event_head;
        }
        NewBytes result;
        const int64_t new_size = head_seen_ - committed_;
        if (new_size <= 0) {
            return result;
        }
        const int64_t offset = committed_ - tail_position;
        if (offset < 0 || offset + new_size > static_cast<int64_t>(available)) {
            result.inconsistent = true;
            return result;
        }
        result.data = payload + offset;
        result.size = static_cast<size_t>(new_size);
        return result;
    }

    /// Notes that @p bytes more have been asked to be committed with commit_raw_bytes().
    void note_committed(size_t bytes) {
        committed_ += static_cast<int64_t>(bytes);
    }

    /// How many bytes have been asked to be committed in all.
    [[nodiscard]] int64_t committed() const {
        return committed_;
    }

  private:
    int64_t head_seen_{0};
    int64_t committed_{0};
};

} // namespaces
