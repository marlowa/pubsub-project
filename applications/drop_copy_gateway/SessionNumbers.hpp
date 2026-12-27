#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>
#include <tuple>
#include <vector>

namespace drop_copy_gateway {

/**
 * @brief The file of numbers of one drop copy session for one trading day, and what it says.
 *
 * The drop copy service keeps no copy of the messages it sends (docs/venue/drop_copy.md, section 4.2). For each session
 * it writes down instead which outbound sequence number each message took, and for a report which topic record it
 * carried, so that a resend request can be answered by reading those records again from the publisher, and every other
 * number in the range answered with a gap fill. It also writes down the number it expects next from the client, and how
 * far through the topic's records it has looked, so that a service started again during the day carries on where it
 * was. The session messages, a Logon, a heartbeat, a test request, take outbound numbers too and are in no WAL, which is
 * why the numbers are written down and not worked out again from the topic.
 *
 * The file is written by appending one line for each change, before the message the line describes is sent, so that
 * a service that stops between the two has written down at least what the client has seen:
 *
 *     O <outbound number> <record number>   a message was sent on that number; the record number is 0 for a session
 *                                           message, which carries no report
 *     I <number>                            the number expected next from the client
 *     P <record number>                     every topic record up to this one has been looked at
 *     Z                                     both directions started again at 1, at the client's request
 *
 * A line that cannot be read means the file is damaged, and the service does not start (section 9).
 *
 * The file survives the service stopping and being started again. It is written, not synchronised to the disk, for
 * each message, so a failure of the machine itself can lose its last lines: the outbound numbers the client saw would
 * then be above what the file says, and the client would refuse the lower numbers it is sent next, which an operator
 * resolves by resetting the session's numbers with the client.
 */
class SessionNumbers {
  public:
    /// What open() does when the file is not there.
    enum class WhenMissing : uint8_t {
        Create, ///< The trading day is starting: the file is created, empty.
        Refuse  ///< The trading day has already started, so the file was there and has been lost: it is an error.
    };

    ~SessionNumbers();
    SessionNumbers() = default;
    SessionNumbers(const SessionNumbers&) = delete;
    SessionNumbers& operator=(const SessionNumbers&) = delete;
    SessionNumbers(SessionNumbers&& other);
    SessionNumbers& operator=(SessionNumbers&& other);

    /**
     * @brief Reads the file at @p path, or creates it empty, and opens it to be appended to.
     *
     * @param[in] path         The file.
     * @param[in] when_missing Whether a missing file is created or is an error.
     * @return Whether the file was read or created, and what was wrong if it was not.
     */
    [[nodiscard]] std::tuple<bool, std::string> open(const std::string& path, WhenMissing when_missing);

    /// The outbound sequence number the next new message takes.
    [[nodiscard]] int32_t next_outbound() const {
        return next_outbound_;
    }
    /// The sequence number expected next from the client.
    [[nodiscard]] int32_t expected_inbound() const {
        return expected_inbound_;
    }
    /// Every topic record up to this one has been looked at; 0 when none has.
    [[nodiscard]] int64_t position() const {
        return position_;
    }
    /// The highest topic record number sent to the client as a report; 0 when none has been.
    [[nodiscard]] int64_t last_report_record() const {
        return last_report_record_;
    }
    /// The topic record carried by the message sent on @p outbound, or 0 if that message carried no report or is not known.
    [[nodiscard]] int64_t record_of_outbound(int32_t outbound) const {
        if (outbound < 1 || static_cast<size_t>(outbound) >= record_of_outbound_.size()) {
            return 0;
        }
        return record_of_outbound_[static_cast<size_t>(outbound)];
    }
    /// The file's path.
    [[nodiscard]] const std::string& path() const {
        return path_;
    }

    /**
     * @brief Writes down that a new message is being sent on next_outbound(), and moves it on by one.
     * @param[in] record The topic record the message carries, or 0 for a session message.
     * @return Whether the line was written.
     */
    [[nodiscard]] bool note_sent(int64_t record);

    /// Writes down the number expected next from the client. Returns whether the line was written.
    [[nodiscard]] bool note_expected_inbound(int32_t expected);

    /// Writes down that every topic record up to @p record has been looked at, if that is further than before.
    /// Returns whether the line was written, or was not needed.
    [[nodiscard]] bool note_position(int64_t record);

    /// Writes down that both directions start again at 1. Returns whether the line was written.
    [[nodiscard]] bool note_reset();

  private:
    [[nodiscard]] bool append(const std::string& line);
    void close_file();

    std::string path_;
    int file_descriptor_{-1};
    int32_t next_outbound_{1};
    int32_t expected_inbound_{1};
    int64_t position_{0};
    int64_t last_report_record_{0};
    // Indexed by outbound number; element 0 is not used.
    std::vector<int64_t> record_of_outbound_;
};

} // namespaces
