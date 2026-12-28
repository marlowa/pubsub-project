// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/WalReadingThread.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <pubsub_itc_fw/AllocatorConfiguration.hpp>
#include <pubsub_itc_fw/ApplicationThread.hpp>
#include <pubsub_itc_fw/ApplicationThreadConfiguration.hpp>
#include <pubsub_itc_fw/EventMessage.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/PreconditionAssertion.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QueueConfiguration.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/Reactor.hpp>
#include <pubsub_itc_fw/ThreadID.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalFollowing.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <replication_messages.hpp>

namespace pubsub_itc_fw {

ApplicationThreadConfiguration WalReadingThread::thread_configuration() {
    ApplicationThreadConfiguration configuration;
    configuration.stays_on_background_cores = true;
    return configuration;
}

WalReadingThread::WalReadingThread(ConstructorToken token, QuillLogger& logger, Reactor& reactor, const std::string& thread_name, ThreadID thread_id,
                                   const QueueConfiguration& queue_config, const AllocatorConfiguration& allocator_config, ThreadID owner_thread_id,
                                   std::string wal_directory, const WalFollowingPositions& positions, std::vector<WalRecordConverter> converters,
                                   WalApplicationValueReader application_value_reader)
    : ApplicationThread(token, logger, reactor, thread_name, thread_id, queue_config, allocator_config, thread_configuration())
    , owner_thread_id_(owner_thread_id)
    , wal_directory_(std::move(wal_directory))
    , positions_(positions)
    , converters_(std::move(converters))
    , application_value_reader_(std::move(application_value_reader)) {
    if (converters_.empty()) {
        throw PreconditionAssertion("WalReadingThread: at least one converter is needed", __FILE__, __LINE__);
    }
}

void WalReadingThread::on_itc_message(const EventMessage& message) {
    const std::unique_ptr<WalReadingCommand> command = take_carried<WalReadingCommand>(message);
    if (command == nullptr) {
        PUBSUB_LOG_STR(get_logger(), FwLogLevel::Warning, "WalReadingThread: an inter-thread message that is not a command -- ignored");
        return;
    }
    switch (command->kind) {
        case WalReadingCommand::Kind::Serve:
            serve(*command);
            return;
        case WalReadingCommand::Kind::Continue: {
            const auto found = followers_.find(command->connection.get_value());
            if (found == followers_.end()) {
                return; // stopped meanwhile
            }
            found->second->sending = true;
            found->second->round_limit = positions_.limit(found->second->limit);
            send_batch(*found->second);
            return;
        }
        case WalReadingCommand::Kind::Stop:
            stop(command->connection);
            return;
        case WalReadingCommand::Kind::StopAll: {
            followers_.clear();
            answers_.clear();
            answers_for_recipient_.clear();
            answering_connections_.clear();
            auto stopped = std::make_unique<WalReadingReport>();
            stopped->kind = WalReadingReport::Kind::StoppedAll;
            report(std::move(stopped));
            return;
        }
        case WalReadingCommand::Kind::Confirm: {
            // Commands are acted on in the order they arrive, so every earlier one has been.
            auto confirmed = std::make_unique<WalReadingReport>();
            confirmed->kind = WalReadingReport::Kind::Confirmed;
            report(std::move(confirmed));
            return;
        }
        case WalReadingCommand::Kind::Answer:
            answer(*command);
            return;
        case WalReadingCommand::Kind::CarryOnAnswering: {
            const auto found = answers_.find(command->answer_id);
            // An answer not found was stopped meanwhile.
            if (found != answers_.end()) {
                carry_on(*found->second);
            }
            return;
        }
        case WalReadingCommand::Kind::BatchTaken: {
            const auto found = answers_.find(command->answer_id);
            // An answer not found was stopped meanwhile. One not waiting has been told twice of the same batch.
            if (found != answers_.end() && found->second->stage == Answer::Stage::BatchSent) {
                found->second->stage = Answer::Stage::Sending;
                carry_on(*found->second);
            }
            return;
        }
        case WalReadingCommand::Kind::StopAnswer: {
            remove_answer(command->answer_id);
            return;
        }
        case WalReadingCommand::Kind::StopAnswers: {
            stop_answers(command->recipient);
            return;
        }
    }
}

void WalReadingThread::stop(ConnectionID connection) {
    followers_.erase(connection.get_value());
    answering_connections_.erase(connection.get_value());
    std::vector<uint64_t> stopped;
    for (const auto& [answer_id, answer] : answers_) {
        if (answer->connection == connection) {
            stopped.push_back(answer_id);
        }
    }
    for (const uint64_t answer_id : stopped) {
        remove_answer(answer_id);
    }
}

void WalReadingThread::on_connection_writable(ConnectionID id) {
    const auto found = followers_.find(id.get_value());
    if (found != followers_.end() && found->second->sending) {
        send_batch(*found->second);
    }
    const auto answering = answering_connections_.find(id.get_value());
    if (answering != answering_connections_.end()) {
        answering->second.waiting_until_writable = false;
        take_turns(id);
    }
}

void WalReadingThread::serve(const WalReadingCommand& command) {
    if (command.converter < 0 || static_cast<size_t>(command.converter) >= converters_.size()) {
        throw PreconditionAssertion(fmt::format("WalReadingThread: no converter {}", command.converter), __FILE__, __LINE__);
    }
    auto follower = std::make_unique<Follower>();
    follower->connection = command.connection;
    follower->limit = command.limit;
    follower->converter = command.converter;
    follower->last_sent_seq_no = command.after_seq_no;
    follower->serving = command.serving;
    follower->sending = true;
    follower->round_limit = positions_.limit(command.limit);
    follower->cursor.open(wal_directory_, command.start);
    // Every record before the start is one the follower holds: the start is at or before the record after after_seq_no.
    follower->resume_at = command.start;
    Follower& served = *follower;
    followers_[command.connection.get_value()] = std::move(follower);
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "WalReadingThread: sending connection {} every record after {}, read from the WAL",
               command.connection.get_value(), command.after_seq_no);
    // Before the first record, and after every record of an earlier serving of this connection, which this thread
    // sent before it acted on this command.
    if (command.started.has_value()) {
        WalFollowStarted started = command.started->message;
        if (command.started->application_value_from_wal && application_value_reader_) {
            started.application_value = read_application_value();
            PUBSUB_LOG(get_logger(), FwLogLevel::Info, "WalReadingThread: the application's value for connection {}, read from the newest records, is {}",
                       command.connection.get_value(), started.application_value);
        }
        send_pdu(command.connection, WalFollowStarted::message_pdu_id, 0, started);
    }
    send_batch(served);
}

bool WalReadingThread::read_next_record(Follower& follower, WalPosition written) {
    // Only before the published write position: everything there is completely written.
    while (is_before(follower.cursor.position(), written)) {
        int64_t record_id = 0;
        const uint8_t* bytes = nullptr;
        size_t size = 0;
        if (!follower.cursor.read_next(record_id, bytes, size)) {
            // The cursor lists the segment files when it is opened, so a segment created since is
            // unknown to it. Opening it again at its own position finds it.
            const WalPosition at = follower.cursor.position();
            follower.cursor.open(wal_directory_, at);
            if (!follower.cursor.read_next(record_id, bytes, size)) {
                return false;
            }
        }
        if (record_id <= follower.last_sent_seq_no) {
            follower.resume_at = follower.cursor.position();
            continue; // the follower holds it already
        }
        follower.holding = true;
        follower.held_seq_no = record_id;
        follower.held_bytes = bytes;
        follower.held_size = size;
        follower.held_end = follower.cursor.position();
        return true;
    }
    return false;
}

void WalReadingThread::send_batch(Follower& follower) {
    // The limit as it was read when this round started, not as it is now: a round ends at it, so that the
    // owning thread can count a round that falls short and act once three in a row have, which is what
    // makes the hand-over end while records go on being released. Read anew at each batch, a round would
    // chase a limit that rises as fast as the follower takes records, and never end. The limit was read
    // before the write position read here, and the owning thread publishes the position of a record
    // before it publishes the record as written, committed or released, so the limit is never ahead of
    // the position.
    const int64_t limit = follower.round_limit;
    const WalPosition written = positions_.write_position();

    int sent_in_batch = 0;
    int examined_in_batch = 0;
    while (sent_in_batch < records_per_batch && examined_in_batch < records_examined_per_batch) {
        if (!follower.holding && !read_next_record(follower, written)) {
            break; // nothing more written yet
        }
        ++examined_in_batch;
        if (follower.held_seq_no > limit) {
            break; // held until the limit passes it
        }
        // A record whose contents cannot be read, or that the converter finds damaged, may have been one
        // the follower needed. Passing over it would let the follower be handed over as complete when it
        // is not, so serving stops here, and the owning thread is told which record it was.
        const std::optional<WalEntryContents> contents = read_wal_entry_contents(follower.held_bytes, follower.held_size);
        ConvertedRecord converted = ConvertedRecord::damaged();
        if (contents.has_value()) {
            encoded_.clear();
            converted = converters_[static_cast<size_t>(follower.converter)](follower.held_seq_no, *contents, encoded_);
        }
        if (converted.outcome == ConvertedRecord::Outcome::Damaged) {
            report_damaged(follower);
            return; // the follower is no longer served, and its entry is gone
        }
        if (converted.outcome == ConvertedRecord::Outcome::Send && !encoded_.empty()) {
            send_pdu_payload(follower.connection, converted.pdu_id, follower.held_seq_no, encoded_.data(), encoded_.size());
            ++follower.records_sent;
            ++sent_in_batch;
        }
        follower.last_sent_seq_no = follower.held_seq_no;
        follower.resume_at = follower.held_end;
        follower.holding = false;
    }

    if (sent_in_batch == records_per_batch || examined_in_batch == records_examined_per_batch) {
        const auto now = std::chrono::steady_clock::now();
        if (now - follower.progress_reported_at >= progress_interval) {
            follower.progress_reported_at = now;
            auto progress = std::make_unique<WalReadingReport>();
            progress->kind = WalReadingReport::Kind::Progress;
            progress->connection = follower.connection;
            progress->reached_seq_no = follower.last_sent_seq_no;
            progress->records_sent = follower.records_sent;
            progress->serving = follower.serving;
            report(std::move(progress));
        }
        // There may be more: send it once the connection has taken this batch. A batch that examined
        // many records and sent few, because the converter passes over most of them, yields the same
        // way, so that no one follower holds this thread for long.
        request_writable_notification_for_connection_owned_elsewhere(follower.connection);
        return;
    }

    // Everything up to the limit as read above has been sent.
    follower.sending = false;
    auto reached = std::make_unique<WalReadingReport>();
    reached->kind = WalReadingReport::Kind::Reached;
    reached->connection = follower.connection;
    reached->reached_seq_no = limit;
    reached->records_sent = follower.records_sent;
    reached->serving = follower.serving;
    reached->resume_at = follower.resume_at;
    report(std::move(reached));
}

void WalReadingThread::report_damaged(Follower& follower) {
    // Info, not Error: a follower asks again after this, and is refused again, so the application, which can
    // tell the first time from the next, says it once as an Error.
    PUBSUB_LOG(get_logger(), FwLogLevel::Info,
               "WalReadingThread: record {} in the WAL cannot be read for connection {} -- serving stops, and the follower is not handed over",
               follower.held_seq_no, follower.connection.get_value());
    auto damaged = std::make_unique<WalReadingReport>();
    damaged->kind = WalReadingReport::Kind::Damaged;
    damaged->connection = follower.connection;
    damaged->reached_seq_no = follower.held_seq_no;
    damaged->records_sent = follower.records_sent;
    damaged->serving = follower.serving;
    report(std::move(damaged));
    followers_.erase(follower.connection.get_value());
}

void WalReadingThread::answer(const WalReadingCommand& command) {
    if (command.answerer == nullptr || !command.answerer->select || !command.answerer->encode_record || !command.answerer->encode_close) {
        throw PreconditionAssertion("WalReadingThread: an answer needs an answerer with all three of its functions", __FILE__, __LINE__);
    }
    // Answers are told apart by their numbers. A second answer with the number of one still open would replace the open one
    // part of the way through, and its number would be in its recipient's queue twice, so every answer behind it would wait for ever.
    if (answers_.count(command.answer_id) != 0) {
        throw PreconditionAssertion(fmt::format("WalReadingThread: answer {} was asked for while an answer with that number is still open", command.answer_id),
                                    __FILE__, __LINE__);
    }
    auto answer = std::make_unique<Answer>();
    answer->id = command.answer_id;
    answer->connection = command.connection;
    answer->recipient = command.recipient;
    answer->answerer = command.answerer;
    answer->after_seq_no = command.after_seq_no;
    // What it reads up to is fixed when it starts.
    answer->through_seq_no = command.through_seq_no;
    answer->limit = command.limit;
    answer->keep_newest = command.keep_newest;
    answer->skip_newest = command.skip_newest;
    answer->last_seq_no = command.after_seq_no;
    answers_[command.answer_id] = std::move(answer);
    std::deque<uint64_t>& in_order = answers_for_recipient_[command.recipient];
    in_order.push_back(command.answer_id);
    // One at a time for each recipient, in the order asked: a later answer waits until every earlier one is closed.
    if (in_order.size() == 1) {
        carry_on_later(command.answer_id);
    }
}

void WalReadingThread::carry_on_later(uint64_t answer_id) {
    auto carry_on_command = std::make_unique<WalReadingCommand>();
    carry_on_command->kind = WalReadingCommand::Kind::CarryOnAnswering;
    carry_on_command->answer_id = answer_id;
    post_message(get_thread_id(), carry(get_thread_id(), std::move(carry_on_command)));
}

void WalReadingThread::carry_on(Answer& answer) {
    if (answer.stage == Answer::Stage::Waiting) {
        start(answer);
    }
    if (answer.stage == Answer::Stage::FindingStart && !find_start(answer)) {
        carry_on_later(answer.id);
        return;
    }
    const ConnectionID connection = answer.connection;
    answering_connections_[connection.get_value()].ready.push_back(answer.id);
    take_turns(connection);
}

void WalReadingThread::start(Answer& answer) {
    // Records up to the request's limit, and only bytes completely written: the limit is published after the position of
    // the record, so it is never ahead of the write position read after it. Both are read when the answer starts, not
    // when it was asked for, so that it reads everything there is by then, as answering the requests one after the other
    // on the owning thread would.
    const int64_t limit = positions_.limit(answer.limit);
    answer.through_seq_no = answer.through_seq_no > 0 ? std::min(answer.through_seq_no, limit) : limit;
    answer.written = positions_.write_position();
    answer.next_segment = answer.written.segment;
    answer.stage = Answer::Stage::FindingStart;
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "WalReadingThread: answering request {} on connection {}, from the records after {} up to {}", answer.id,
               answer.connection.get_value(), answer.after_seq_no, answer.through_seq_no);
    if (answer.answerer->encode_open) {
        encoded_.clear();
        const int16_t open_pdu_id = answer.answerer->encode_open(encoded_);
        send_pdu_payload(answer.connection, open_pdu_id, 0, encoded_.data(), encoded_.size());
    }
}

bool WalReadingThread::find_start(Answer& answer) {
    // How many of the newest are wanted decides where to start, so they have to be counted. Otherwise every record chosen in
    // the range is sent, and only the segment that holds the first of the range is looked for.
    const bool counting = answer.keep_newest > 0 || answer.skip_newest > 0;
    const int segments = counting ? 1 : segments_per_turn;
    for (int looked_at = 0; looked_at < segments; ++looked_at) {
        const uint64_t segment = answer.next_segment;
        int64_t first_in_segment = 0;
        if (counting) {
            count_segment(answer, first_in_segment);
        } else {
            first_in_segment = first_record_in(segment, answer.written);
        }
        const bool enough = answer.keep_newest > 0 && answer.counted >= answer.keep_newest;
        // A segment beginning at or before the first record wanted holds the oldest the answer can need, and a segment that
        // holds no record means every older one is gone too. The newest is the exception: it can hold none yet.
        const bool newest_and_empty = first_in_segment == 0 && segment == answer.written.segment;
        const bool reached_the_start = segment == 0 || (first_in_segment == 0 ? !newest_and_empty : first_in_segment <= answer.after_seq_no + 1);
        if (enough || reached_the_start) {
            send_from(answer, segment);
            return true;
        }
        answer.next_segment = segment - 1;
    }
    return false;
}

int64_t WalReadingThread::first_record_in(uint64_t segment, WalPosition written) {
    if (!is_before(WalPosition{segment, 0}, written)) {
        return 0;
    }
    WalCursor cursor;
    cursor.open(wal_directory_, WalPosition{segment, 0}, WalCursor::ReadAhead::pages_read_only);
    int64_t record_id = 0;
    const uint8_t* bytes = nullptr;
    size_t size = 0;
    // A record from a later segment means that this one does not exist, and the cursor has moved on to the next that does.
    return cursor.read_next(record_id, bytes, size) && cursor.position().segment == segment ? record_id : 0;
}

void WalReadingThread::count_segment(Answer& answer, int64_t& first_in_segment) {
    WalCursor cursor;
    cursor.open(wal_directory_, WalPosition{answer.next_segment, 0});
    while (is_before(cursor.position(), answer.written)) {
        int64_t record_id = 0;
        const uint8_t* bytes = nullptr;
        size_t size = 0;
        // A record from a later segment means this one is finished, or that it does not exist and the cursor has moved
        // on to the next that does.
        if (!cursor.read_next(record_id, bytes, size) || cursor.position().segment != answer.next_segment) {
            return;
        }
        if (first_in_segment == 0) {
            first_in_segment = record_id;
        }
        if (choose(answer, record_id, bytes, size)) {
            ++answer.counted;
        }
    }
}

void WalReadingThread::send_from(Answer& answer, uint64_t segment) {
    answer.limited = answer.keep_newest > 0 || answer.skip_newest > 0;
    if (answer.limited) {
        // The newest keep_newest of those counted, less the newest skip_newest. Those counted before them are older than was asked for.
        const int64_t kept = answer.keep_newest > 0 ? std::min(answer.counted, answer.keep_newest) : answer.counted;
        answer.still_to_pass_over = answer.counted - kept;
        answer.still_to_send = std::max<int64_t>(kept - answer.skip_newest, 0);
    }
    answer.cursor.open(wal_directory_, WalPosition{segment, 0});
    answer.stage = Answer::Stage::Sending;
}

bool WalReadingThread::choose(const Answer& answer, int64_t record_id, const uint8_t* bytes, size_t size) {
    if (record_id <= answer.after_seq_no || record_id > answer.through_seq_no) {
        return false;
    }
    const std::optional<WalEntryContents> contents = read_wal_entry_contents(bytes, size);
    if (!contents.has_value()) {
        return false;
    }
    chosen_.kept.clear();
    chosen_.seq_no = record_id;
    chosen_.wall_time_ns = contents->wall_time_ns;
    return answer.answerer->select(record_id, *contents, chosen_.kept);
}

void WalReadingThread::take_turns(ConnectionID connection) {
    const auto found = answering_connections_.find(connection.get_value());
    if (found == answering_connections_.end() || found->second.waiting_until_writable) {
        return;
    }
    AnsweringConnection& answering = found->second;
    std::vector<uint64_t> more_to_send;
    bool sent = false;
    for (int turn = 0; turn < answers_per_turn && !answering.ready.empty(); ++turn) {
        const uint64_t answer_id = answering.ready.front();
        answering.ready.pop_front();
        const auto answer = answers_.find(answer_id);
        if (answer == answers_.end()) {
            continue;
        }
        const int64_t sent_before = answer->second->records_sent;
        const BatchResult result = send_answer_batch(*answer->second);
        sent = sent || answer->second->records_sent != sent_before;
        if (result == BatchResult::Finished) {
            close_answer(*answer->second);
            sent = true;
        } else if (result == BatchResult::MoreToSend && answer->second->answerer->encode_batch_end) {
            end_batch(*answer->second);
        } else if (result == BatchResult::MoreToSend) {
            more_to_send.push_back(answer_id);
        } else {
            carry_on_later(answer_id);
        }
    }
    // Behind those that have not had a turn yet.
    answering.ready.insert(answering.ready.end(), more_to_send.begin(), more_to_send.end());
    if (sent) {
        // The next turns once the connection has taken these batches. Asked for once, however many answers wait on it: a
        // connection remembers only one such request.
        answering.waiting_until_writable = true;
        request_writable_notification_for_connection_owned_elsewhere(connection);
    } else if (!answering.ready.empty()) {
        // Nothing was sent, so nothing will say that the connection can take more.
        const uint64_t next = answering.ready.front();
        answering.ready.pop_front();
        carry_on_later(next);
    }
}

WalReadingThread::BatchResult WalReadingThread::send_answer_batch(Answer& answer) {
    int sent_in_batch = 0;
    int examined_in_batch = 0;
    while (sent_in_batch < records_per_batch && examined_in_batch < records_examined_per_batch) {
        if ((answer.limited && answer.still_to_send == 0) || !is_before(answer.cursor.position(), answer.written)) {
            return BatchResult::Finished;
        }
        int64_t record_id = 0;
        const uint8_t* bytes = nullptr;
        size_t size = 0;
        if (!answer.cursor.read_next(record_id, bytes, size) || record_id > answer.through_seq_no) {
            return BatchResult::Finished;
        }
        ++examined_in_batch;
        if (!choose(answer, record_id, bytes, size)) {
            continue;
        }
        if (answer.still_to_pass_over > 0) {
            --answer.still_to_pass_over;
            continue;
        }
        encoded_.clear();
        const int16_t pdu_id = answer.answerer->encode_record(chosen_, encoded_);
        if (!encoded_.empty()) {
            send_pdu_payload(answer.connection, pdu_id, record_id, encoded_.data(), encoded_.size());
            ++answer.records_sent;
            ++sent_in_batch;
        }
        answer.last_seq_no = record_id;
        --answer.still_to_send;
    }
    return sent_in_batch > 0 ? BatchResult::MoreToSend : BatchResult::MoreToRead;
}

void WalReadingThread::end_batch(Answer& answer) {
    encoded_.clear();
    const int16_t pdu_id = answer.answerer->encode_batch_end(answer.id, encoded_);
    send_pdu_payload(answer.connection, pdu_id, 0, encoded_.data(), encoded_.size());
    answer.stage = Answer::Stage::BatchSent;
}

void WalReadingThread::stop_answers(const std::string& recipient) {
    const auto found = answers_for_recipient_.find(recipient);
    if (found == answers_for_recipient_.end()) {
        return;
    }
    // Taken out whole, so that stopping the first does not start the next.
    const std::deque<uint64_t> stopped = std::move(found->second);
    answers_for_recipient_.erase(found);
    for (const uint64_t answer_id : stopped) {
        answers_.erase(answer_id);
    }
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "WalReadingThread: stopped {} request(s) for '{}', which has gone", stopped.size(), recipient);
}

void WalReadingThread::close_answer(Answer& answer) {
    WalAnswerSummary summary;
    summary.records_sent = answer.records_sent;
    summary.last_seq_no = answer.last_seq_no;
    summary.asked_for = answer.keep_newest > 0 ? answer.keep_newest - answer.skip_newest : 0;
    encoded_.clear();
    const int16_t close_pdu_id = answer.answerer->encode_close(summary, encoded_);
    if (close_pdu_id != 0 && !encoded_.empty()) {
        send_pdu_payload(answer.connection, close_pdu_id, 0, encoded_.data(), encoded_.size());
    }
    auto answered = std::make_unique<WalReadingReport>();
    answered->kind = WalReadingReport::Kind::Answered;
    answered->connection = answer.connection;
    answered->answer_id = answer.id;
    answered->records_sent = answer.records_sent;
    answered->reached_seq_no = answer.last_seq_no;
    report(std::move(answered));
    PUBSUB_LOG(get_logger(), FwLogLevel::Info, "WalReadingThread: answered request {} on connection {} with {} record(s), the last {}", answer.id,
               answer.connection.get_value(), answer.records_sent, answer.last_seq_no);
    remove_answer(answer.id);
}

void WalReadingThread::remove_answer(uint64_t answer_id) {
    const auto answer = answers_.find(answer_id);
    if (answer == answers_.end()) {
        return;
    }
    const std::string recipient = answer->second->recipient;
    answers_.erase(answer);
    const auto found = answers_for_recipient_.find(recipient);
    if (found == answers_for_recipient_.end() || found->second.empty()) {
        throw PubSubItcException(fmt::format("WalReadingThread: answer {} was open and in no recipient's queue", answer_id));
    }
    std::deque<uint64_t>& in_order = found->second;
    const bool was_being_answered = in_order.front() == answer_id;
    in_order.erase(std::remove(in_order.begin(), in_order.end(), answer_id), in_order.end());
    if (in_order.empty()) {
        answers_for_recipient_.erase(found);
    } else if (was_being_answered) {
        carry_on_later(in_order.front());
    }
}

int64_t WalReadingThread::read_application_value() {
    // Only committed records, and only bytes completely written: the committed position is published after the
    // position of the record, so it is never ahead of the write position read after it.
    const int64_t committed = positions_.limit(FollowerLimit::LastCommitted);
    const WalPosition written = positions_.write_position();
    uint64_t segment = written.segment;
    for (int read = 0; read < application_value_segments; ++read) {
        WalCursor cursor;
        cursor.open(wal_directory_, WalPosition{segment, 0});
        bool found = false;
        int64_t highest = 0;
        while (is_before(cursor.position(), written)) {
            int64_t record_id = 0;
            const uint8_t* bytes = nullptr;
            size_t size = 0;
            // A record from a later segment means this one is finished, or that it does not exist and the cursor has
            // moved on to the next that does.
            if (!cursor.read_next(record_id, bytes, size) || cursor.position().segment != segment) {
                break;
            }
            if (record_id > committed) {
                continue;
            }
            const std::optional<WalEntryContents> contents = read_wal_entry_contents(bytes, size);
            if (!contents.has_value()) {
                continue;
            }
            const std::optional<int64_t> value = application_value_reader_(record_id, *contents);
            if (value.has_value() && (!found || *value > highest)) {
                highest = *value;
                found = true;
            }
        }
        if (found) {
            return highest;
        }
        if (segment == 0) {
            break;
        }
        --segment;
    }
    return 0;
}

void WalReadingThread::report(std::unique_ptr<WalReadingReport> report_to_send) {
    post_message(owner_thread_id_, carry(get_thread_id(), std::move(report_to_send)));
}

} // namespaces
