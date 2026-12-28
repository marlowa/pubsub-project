#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ConnectionID.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/WalCursor.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>

namespace pubsub_itc_fw {

/**
 * @brief Reads a WAL for the components that follow it, and sends each the records it lacks, on a
 *        thread of its own.
 *
 * The thread that owns the WAL writes it and sends new records to the followers it has handed over.
 * A follower that is catching up is sent the older records by this thread instead, so that the
 * owning thread, which sequences orders, never reads the WAL for anyone else (BUG-0133). The design is
 * docs/availability/following_the_wal.md, section 3.2; WalFollowerService runs it from the owning
 * thread.
 *
 * For each follower it is asked to serve, it reads the records after the follower's position with a
 * WalCursor, turns each into the follower's message with the converter it was told to use, and sends
 * it on the follower's connection, which the owning thread owns. Three rules govern what it does:
 *
 * - **It never reads bytes that may still be being written.** It reads only before the write
 *   position the owning thread publishes after each record (WalFollowingPositions).
 * - **It sends only what the follower may be sent:** no record numbered above the follower's limit.
 *   A record read and found above the limit is held, not lost, until the next round.
 * - **It sends only as fast as the connection takes the records:** a batch at a time, asking after
 *   each to be told when the connection can take more.
 *
 * It reads the follower's limit once at the start of each round, when it is told to serve the follower
 * or to carry on, and when it has sent every record up to that limit it reports the position to the
 * owning thread and sends nothing more to that follower until told to carry on.
 *
 * **It also answers requests** (WalReadingCommand::Kind::Answer), so that the owning thread never reads
 * the WAL to answer one either (docs/availability/member_reports_read_off_the_order_thread.md). An answer is the
 * records in a range that the request's WalAnswerer chooses, sent oldest first. It is made in two steps:
 *
 * - **Finding where to start.** The segments are looked at from the newest back. A request for every record in its range
 *   needs only the first record of each segment, until one begins at or before the first record wanted. A request for the
 *   newest so many has the chosen records of each segment counted, until there are as many as asked for.
 * - **Sending.** The records are read forwards from there and each chosen one is sent, a batch at a time, as the connection
 *   takes them. Then the answer is closed and reported.
 *
 * So an answer takes the same memory however many records it sends: a place in the WAL and some counts. It reads records up to the
 * limit the request names, the last written or the last committed, and only bytes completely written.
 *
 * **Answers for one recipient are sent one after another, in the order asked, and never mixed**: a gateway sent a
 * member's undelivered reports in the middle of its resend would number them wrongly. Answers for different recipients are worked on in
 * turn, a batch of each, so that a long one does not keep the others waiting. After each batch, and each time it has
 * looked at many records without filling one, the thread turns to its other work, so that answers do not stop a follower
 * being caught up, nor the reverse.
 *
 * It owns no connection and takes no lock. It stays on the component's background cores, so it needs
 * no core of its own, and between catch-ups it is blocked on its queue.
 *
 * **Threading.** Everything here runs on this thread. The owning thread reaches it only through
 * WalReadingCommand messages, and it answers only with WalReadingReport messages.
 */
class WalReadingThread : public ApplicationThread {
  public:
    /// The most records sent to one follower before waiting to be told its connection can take more.
    static constexpr int records_per_batch = 256;
    /// The most records read for one follower in one batch, sent or passed over by its converter.
    static constexpr int records_examined_per_batch = 4096;
    /// The most answers sent a batch each on one connection before waiting to be told it can take more. With
    /// records_per_batch, it keeps what waits on the connection far below the most the framework lets wait on one.
    static constexpr int answers_per_turn = 16;
    /// The most segments looked at in one turn for an answer that needs only the first record of each.
    static constexpr int segments_per_turn = 64;
    /// How often the owning thread is told how far a follower being caught up has been sent.
    static constexpr std::chrono::milliseconds progress_interval{100};
    /// The most segments read back from the newest to find the application's value for WalFollowStarted.
    static constexpr int application_value_segments = 64;

    /**
     * @param[in] token           From ApplicationThread::create, the only way to make one.
     * @param[in] logger          The process's Quill logger.
     * @param[in] reactor         The reactor this thread is registered with.
     * @param[in] thread_name     The thread's name, for the Quill log.
     * @param[in] thread_id       The thread's id.
     * @param[in] queue_config    The thread's message queue.
     * @param[in] allocator_config The thread's allocators.
     * @param[in] owner_thread_id The thread that owns the WAL, to which reports are sent.
     * @param[in] wal_directory   The directory of the WAL's segment files.
     * @param[in] positions       Published by the owning thread; outlives this thread.
     * @param[in] converters      One for each kind of follower, indexed by WalReadingCommand::converter.
     * @param[in] application_value_reader Reads the application's value for WalFollowStarted from a record, for a
     *                            start that asks for it (WalFollowStart::application_value_from_wal); may be empty.
     */
    WalReadingThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                     const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config, ThreadID owner_thread_id,
                     std::string wal_directory, const WalFollowingPositions& positions, std::vector<WalRecordConverter> converters,
                     WalApplicationValueReader application_value_reader);

    /// The configuration every reading thread has: it stays on the background cores.
    [[nodiscard]] static ApplicationThreadConfiguration thread_configuration();

  protected:
    void on_itc_message(const EventMessage& message) override;
    void on_connection_writable(ConnectionID id) override;

  private:
    struct Follower {
        ConnectionID connection;
        FollowerLimit limit{FollowerLimit::LastCommitted};
        int converter{0};
        WalCursor cursor;
        int64_t last_sent_seq_no{0}; ///< The follower holds or has been sent every record up to here.
        int64_t records_sent{0};
        uint64_t serving{0};
        /// The follower's limit as it was read when this round started; the round ends at it.
        int64_t round_limit{0};
        bool sending{false};
        /// A record read and found above the limit, held until the limit passes it. Its bytes stay
        /// valid because nothing more is read from the cursor while it is held.
        bool holding{false};
        int64_t held_seq_no{0};
        const uint8_t* held_bytes{nullptr};
        size_t held_size{0};
        /// Where the held record ends in the WAL.
        WalPosition held_end{};
        /// When the owning thread was last told how far this follower has been sent.
        std::chrono::steady_clock::time_point progress_reported_at{};
        /// A position before which the follower holds or has been sent every record: the end of the last
        /// record read for it and not held, or where reading started. Reported when the follower is handed over.
        WalPosition resume_at{};
    };

    // A request being answered (WalReadingCommand::Kind::Answer).
    struct Answer {
        enum class Stage : int8_t {
            Waiting,      ///< Behind an earlier answer for the same recipient, or just asked for.
            FindingStart, ///< Looking back through the segments for where to start.
            Sending,      ///< Reading forwards and sending.
            BatchSent     ///< Has sent a batch, and waits to be told that the recipient has taken it.
        };
        uint64_t id{0};
        ConnectionID connection;
        std::string recipient;
        std::shared_ptr<const WalAnswerer> answerer;
        int64_t after_seq_no{0};
        int64_t through_seq_no{0};
        int64_t keep_newest{0};
        int64_t skip_newest{0};
        /// The last record the request may be answered with, as a kind of position: written, or committed.
        FollowerLimit limit{FollowerLimit::LastCommitted};
        Stage stage{Stage::Waiting};
        /// The bytes completely written when the answer started: nothing at or after this is read for it.
        WalPosition written{};
        /// FindingStart: the segment to look at next, going back from the newest.
        uint64_t next_segment{0};
        /// FindingStart: how many records chosen have been counted so far.
        int64_t counted{0};
        /// Sending: how many of the first records chosen to pass over, being older than the newest asked for.
        int64_t still_to_pass_over{0};
        /// Sending: whether the number of records to send is limited, and how many of them are left.
        bool limited{false};
        int64_t still_to_send{0};
        WalCursor cursor;
        int64_t records_sent{0};
        int64_t last_seq_no{0};
    };

    // The answers being sent on one connection.
    struct AnsweringConnection {
        /// The answers with a batch to send, in the order they take their turns.
        std::deque<uint64_t> ready;
        /// Whether the connection has been sent batches, and has yet to say that it can take more.
        bool waiting_until_writable{false};
    };

    // What sending one batch of an answer led to.
    enum class BatchResult : int8_t {
        Finished,   ///< Every record has been sent.
        MoreToSend, ///< A batch was sent, and there may be more.
        MoreToRead  ///< Many records were read, none of them chosen, and there may be more.
    };

    void serve(const WalReadingCommand& command);
    void answer(const WalReadingCommand& command);
    // Stops serving the follower on @p connection, and stops every answer on it.
    void stop(ConnectionID connection);
    // Works on the answer: fixes what it reads if it is just starting, or looks further back for where it starts, or lets it
    // take its turn to send.
    void carry_on(Answer& answer);
    // Fixes what the answer reads up to, and where it starts looking.
    void start(Answer& answer);
    // Looks at one segment, or several when only the first record of each is needed. Returns whether the place to start has
    // been found, and the answer made ready to send from it.
    [[nodiscard]] bool find_start(Answer& answer);
    // Reads the segment's first record. Returns its number, or 0 when the segment holds none or does not exist.
    [[nodiscard]] int64_t first_record_in(uint64_t segment, WalPosition written);
    // Counts the records chosen in the next segment, and sets @p first_in_segment to the segment's first record, or 0.
    void count_segment(Answer& answer, int64_t& first_in_segment);
    // Sets the answer to read forwards from the start of @p segment.
    void send_from(Answer& answer, uint64_t segment);
    // Whether the record is one the answer sends; if so, chosen_ holds what the answerer kept of it.
    [[nodiscard]] bool choose(const Answer& answer, int64_t record_id, const uint8_t* bytes, size_t size);
    // Lets the answers ready on @p connection each send a batch, unless the connection has yet to take the last ones.
    void take_turns(ConnectionID connection);
    [[nodiscard]] BatchResult send_answer_batch(Answer& answer);
    // Sends the closing message, reports the answer, and starts the next for the same recipient.
    void close_answer(Answer& answer);
    // Sends the message that ends the batch just sent, after which the answer waits to be told that it has been taken.
    void end_batch(Answer& answer);
    // Stops every answer for @p recipient.
    void stop_answers(const std::string& recipient);
    // Forgets the answer, and starts the next for the same recipient if this one was being answered.
    void remove_answer(uint64_t answer_id);
    // Has this thread carry on with the answer after whatever else is waiting for it.
    void carry_on_later(uint64_t answer_id);
    void send_batch(Follower& follower);
    [[nodiscard]] bool read_next_record(Follower& follower, WalPosition written);
    void report(std::unique_ptr<WalReadingReport> report_to_send);
    // Reports the follower's held record as damaged, and stops serving the follower, whose entry is erased.
    void report_damaged(Follower& follower);
    // The highest value the application's reader gives for a committed record in the newest segment that gives any, or 0.
    [[nodiscard]] int64_t read_application_value();

    ThreadID owner_thread_id_;
    std::string wal_directory_;
    const WalFollowingPositions& positions_;
    std::vector<WalRecordConverter> converters_;
    WalApplicationValueReader application_value_reader_;
    std::unordered_map<int, std::unique_ptr<Follower>> followers_;
    // The answers asked for and not yet closed, by their application's number.
    std::unordered_map<uint64_t, std::unique_ptr<Answer>> answers_;
    // For each recipient, the numbers of its answers in the order asked: only the first is being answered.
    std::unordered_map<std::string, std::deque<uint64_t>> answers_for_recipient_;
    std::unordered_map<int, AnsweringConnection> answering_connections_;
    // The record last chosen by choose().
    WalAnswerRecord chosen_;
    std::vector<uint8_t> encoded_;
};

} // namespaces
