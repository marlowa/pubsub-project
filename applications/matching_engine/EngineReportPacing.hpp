#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <array>
#include <cstdint>
#include <string>

#include <FixOrderLimits.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace matching_engine {

/**
 * @brief What the matching engine thread supplies so that EngineReportPacing can pause and resume the commands arriving,
 *        and learn when a connection for reports has written what was sent on it.
 */
class EngineReportPacingLinksInterface {
  public:
    virtual ~EngineReportPacingLinksInterface() = default;
    /// Stops reading every connection on which a sequencer sends this engine commands, so that TCP stops the sequencer
    /// sending more until reading resumes.
    virtual void pause_reading_commands() = 0;
    /// Reads every connection on which a sequencer sends this engine commands again.
    virtual void resume_reading_commands() = 0;
    /// Asks to be told, through EngineReportPacing::connection_written, when @p connection has nothing waiting to be
    /// written.
    virtual void request_written_notification(const pubsub_itc_fw::ConnectionID& connection) = 0;
};

/**
 * @brief Keeps the reports a matching engine sends no further ahead of what each connection for reports has written than
 *        a fixed number, by pausing the commands arriving while the connection to the leading sequencer catches up
 *        (docs/availability/pacing_the_engines_reports.md, BUG-0234).
 *
 * The framework closes a connection on which 65,536 sends are waiting to be written, as one whose peer has stopped
 * reading. An engine applying commands faster than the sequencer reads its reports, as one catching up does, would reach
 * that limit, and every report sent after the close would be lost. So for each connection for reports this counts the
 * reports sent and not yet known to be written, and the bytes they take. When the count reaches pause_at_reports, or the
 * bytes reach the limit given when this is made, it asks the connection to say
 * when it has nothing waiting. On the connection being paced, the one to the leading sequencer, it also pauses reading
 * the commands, so the engine applies no more until the connection has caught up; the sequencer, which sends only as fast
 * as the connection takes, then stops sending too. When the connection says it has nothing waiting, every report sent
 * before the request is written, and reading resumes.
 *
 * The connection to the other sequencer is counted the same way, so that what it has written is known, but it never
 * pauses anything: a slow follower sequencer must not slow the venue (principle V11).
 *
 * When a connection for reports is lost with reports on it not known to be written, this logs one Error naming the
 * sequencer, how many reports, and the commands they answer, instead of letting them go unremarked.
 *
 * One thread, the engine's, calls every member function.
 */
class EngineReportPacing {
  public:
    /// The most reports sent on a connection and not known to be written before the engine stops applying commands, far
    /// below the framework's limit of 65,536 waiting sends, so that the commands already read when a pause takes effect
    /// cannot carry the connection to that limit.
    static constexpr int64_t pause_at_reports = 4096;

    /// The largest the report of a new order can be, in bytes: it repeats what the order says, and an order is no larger than this.
    static constexpr int64_t largest_report_bytes = static_cast<int64_t>(fix_order_limits::max_order_message_bytes);

    /// The largest the report of a cancelled order can be, in bytes. It repeats none of the order's underlyings or parties, so it
    /// holds only identifiers, prices, quantities and a short text, each with a limit of its own, and these come to less than this.
    static constexpr int64_t largest_cancel_report_bytes = 2048;

    /// More than the envelope of a report takes, in bytes: what is sent, or kept, beside the report itself.
    static constexpr int64_t largest_envelope_bytes = 512;

    /// The most commands from one sequencer that may wait in the engine thread's queue: the reactor stops reading the
    /// connection at this many, so that a pause of the commands takes effect within this many (agreed with Andrew, 9
    /// November 2026; docs/framework/bounding_messages_waiting.md, decision 2).
    static constexpr int64_t commands_waiting_at_most = 1024;

    /**
     * @brief The most bytes of reports that can be sent and not known to be written, when the engine stops taking commands at
     *        @p pause_at_bytes. Every one of them has to be kept, so that it can be sent again if the connection closes.
     *
     * When the engine stops reading commands, some are in its queue already, and it still acts on those. Each can be a new order
     * with a report of the largest size. So can the one that reached the limit. It may also be part of the way through a
     * cancel of many orders, which sends up to @p reports_in_a_piece more. Each report is in an envelope.
     */
    [[nodiscard]] static constexpr int64_t most_bytes_on_their_way(int64_t pause_at_bytes, int64_t reports_in_a_piece) {
        const int64_t most_reports = pause_at_reports + commands_waiting_at_most + 1 + reports_in_a_piece;
        return pause_at_bytes + (commands_waiting_at_most + 1) * largest_report_bytes + reports_in_a_piece * largest_cancel_report_bytes +
               most_reports * largest_envelope_bytes;
    }

    /**
     * @param[in] links          How the commands are paused and resumed, and notification asked for.
     * @param[in] logger         Where a loss is logged.
     * @param[in] pause_at_bytes The engine also stops applying commands when the reports sent on a connection and not known to
     *                           be written take this many bytes, whichever of the two limits is reached first.
     */
    EngineReportPacing(EngineReportPacingLinksInterface& links, pubsub_itc_fw::QuillLogger& logger, int64_t pause_at_bytes);

    /// The connection for reports to the leading sequencer, which is the one paced on, or an invalid one for none.
    void pace_on(const pubsub_itc_fw::ConnectionID& connection);

    /// A report of @p bytes bytes, answering command @p seq_no, has just been sent on @p connection.
    void report_sent(const pubsub_itc_fw::ConnectionID& connection, int64_t seq_no, int64_t bytes);

    /// @p connection has said it has nothing waiting to be written, as asked.
    void connection_written(const pubsub_itc_fw::ConnectionID& connection);

    /// @p connection, a connection for reports to the sequencer named @p sequencer_name, is lost.
    void connection_lost(const pubsub_itc_fw::ConnectionID& connection, const std::string& sequencer_name);

    /// Whether a connection reaching the limit pauses the commands, which it does unless a test turns it off to show what
    /// happens without it. Counting goes on either way.
    void set_pausing(bool pausing) {
        pausing_ = pausing;
    }

    /// What pacing did over a period, for the Quill log.
    struct Summary {
        /// The most reports on any one connection not known to be written at any moment.
        int64_t most_not_known_written{0};
        /// How many times the commands were paused.
        int64_t pauses{0};
    };

    /// What pacing has done since the last call, which starts a new period.
    [[nodiscard]] Summary take_summary() {
        const Summary summary = summary_;
        summary_ = Summary{};
        return summary;
    }

    /// Whether reading the commands is paused now.
    [[nodiscard]] bool paused() const {
        return paused_;
    }

    /// The connection given to pace_on, or an invalid one for none.
    [[nodiscard]] const pubsub_itc_fw::ConnectionID& paced_connection() const {
        return paced_;
    }

    /// How many reports sent on @p connection are not known to be written.
    [[nodiscard]] int64_t not_known_written(const pubsub_itc_fw::ConnectionID& connection) const;

  private:
    // Reports sent on one connection: how many, the bytes they take, and the lowest and highest command they answer.
    struct Reports {
        int64_t count{0};
        int64_t bytes{0};
        int64_t lowest_seq_no{0};
        int64_t highest_seq_no{0};

        void add(int64_t seq_no, int64_t report_bytes);
        void add(const Reports& other);
    };

    // What is known of one connection for reports.
    struct Connection {
        pubsub_itc_fw::ConnectionID id{};
        // Sent before the notification now asked for was asked for: written once it arrives.
        Reports before_request{};
        // Sent since then, or since the last notification when none is asked for.
        Reports since_request{};
        bool notification_asked{false};
    };

    [[nodiscard]] Connection* find(const pubsub_itc_fw::ConnectionID& connection);
    [[nodiscard]] const Connection* find(const pubsub_itc_fw::ConnectionID& connection) const;
    [[nodiscard]] Connection& find_or_add(const pubsub_itc_fw::ConnectionID& connection);
    // Asks for notification on @p connection if enough reports wait on it, and pauses if it is the one paced on.
    void ask_if_needed(Connection& connection);
    void pause();
    void resume();

    EngineReportPacingLinksInterface& links_;
    pubsub_itc_fw::QuillLogger& logger_;
    int64_t pause_at_bytes_;

    // A connection to each sequencer at most.
    std::array<Connection, 2> connections_{};
    pubsub_itc_fw::ConnectionID paced_{};
    bool paused_{false};
    bool pausing_{true};
    Summary summary_{};
};

} // namespaces
