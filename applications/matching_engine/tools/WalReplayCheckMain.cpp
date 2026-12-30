// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/**
 * @file WalReplayCheckMain.cpp
 * @brief wal_replay_check: whether a fresh matching engine, given a sequencer's WAL, produces the reports the WAL holds.
 *
 *   wal_replay_check --wal <directory> --region-capacity <records> --secret-file <file> --work-dir <directory>
 *                    [--engine-reports-after <record> --engine-runs <count>]
 *
 * The sequencer's WAL holds every command, and every report the engine that led sent it, each written when the
 * sequencer received it, with the sequence number of the command it answers. This program reads the WAL once,
 * applies each new order and cancel, in order, to a fresh state machine (MatchingEngineStateMachine) with an empty
 * book, and compares every report the state machine produces with the first copy of the report with the same ExecID
 * in the WAL, field by field. It ignores only the mark that says a report is a possible repeat, and the order in
 * which the sequencer received the reports, which is not the order the engine produced them in when two arrive on
 * different connections.
 *
 * Any difference is a failure, and is printed with the command it belongs to: a report the state machine produced
 * that the WAL does not hold, a report the WAL holds that the state machine did not produce, or a field that differs.
 * It exits 0 when there is none, 1 when there is any, and 2 when it could not do the comparison. Commands after the
 * last one the WAL holds an answer to, with no answer of their own, are counted and not compared: the venue was stopped
 * while their answers were in flight, and the WAL stops before them.
 *
 * The state machine makes each report's ExecID from the sequence number of the command that caused it, its place among
 * that command's reports, and keys derived from the secret in --secret-file and the trading date the command carries.
 * That is what the engine does, so given the engines' secret it names every report as the engine did, whichever
 * engine led and however often it restarted (docs/availability/deterministic_matching_engine.md, sections 3 and 7.2).
 * A CancelBook, a CancelSessionOrders, a TechnicalEvent or a VoidCommands command is applied as the engine applies it. Every VoidCommands record
 * is read first, in a pass of its own, because an engine is told of each void before it reaches the commands the void
 * names (docs/availability/voided_commands.md, section 3.3). A report the engine produced by a
 * decision of its own, not by a command in the WAL, has no command to replay: the cancel of every order when the
 * engine's region could not be used and the sequencer's record named every order (R-0123).
 *
 * With --engine-reports-after and --engine-runs, the reports the WAL holds in records after the one given are taken to
 * be those of matching engines run on the WAL afterwards, one after the other, each catching up from an empty book and
 * sending a report for every command (section 7.2 of docs/availability/deterministic_matching_engine.md). They are not
 * compared as the WAL's own reports are. Instead every report the replay produced must be among them exactly as many
 * times as there were runs, each copy equal to the replayed report and answering the same command, and none may be a
 * report the replay did not produce. So every engine run gave every command the same answer as the replay, and as each
 * other.
 *
 * The book's region is created in the work directory, which must be on a filesystem with room for it (about 250 bytes
 * for each record), never in /tmp, and is removed afterwards. --region-capacity must be the capacity the engine was
 * configured with, because an order arriving when the region is full is refused.
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <fmt/format.h>

#include <SessionIdentity.hpp>
#include <VoidedCommandList.hpp>
#include <matching_engine_test_events.hpp>
#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/PubSubItcException.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>
#include <pubsub_itc_fw/WalEntryContents.hpp>
#include <pubsub_itc_fw/WalPosition.hpp>
#include <pubsub_itc_fw/WalReader.hpp>

#include <fix_orders.hpp>
#include <venue_messages.hpp>

#include "GatewayIds.hpp"
#include "MatchingEngineStateMachine.hpp"
#include "OrderBook.hpp"
#include "ReportIdentifiers.hpp"

namespace {

using matching_engine::CommandSource;
using matching_engine::MatchingEngineOutputsInterface;
using matching_engine::MatchingEngineStateMachine;
using matching_engine::OrderBook;
using matching_engine::ReportIdentifiers;
using matching_engine::ReportIsRepeat;

// What is compared of a report, with its strings copied out. Every field the engine fills in, and the sizes of the
// two groups it echoes.
struct ReportFields {
    std::string order_id;
    std::string exec_id;
    int exec_type{0};
    int ord_status{0};
    std::string symbol;
    int side{0};
    std::string leaves_qty;
    std::string cum_qty;
    std::string avg_px;
    int64_t transact_time{0};
    std::optional<std::string> cl_ord_id;
    std::optional<std::string> orig_cl_ord_id;
    std::optional<int> ord_type;
    std::optional<std::string> price;
    std::optional<std::string> order_qty;
    std::optional<int> time_in_force;
    std::optional<int64_t> expire_time;
    std::optional<int> ord_rej_reason;
    std::optional<std::string> text;
    std::optional<std::string> stop_px;
    std::optional<std::string> account;
    std::optional<std::string> min_qty;
    std::optional<std::string> max_floor;
    std::optional<std::string> security_id;
    std::optional<std::string> security_id_source;
    std::optional<std::string> ex_destination;
    std::optional<std::string> exec_inst;
    size_t party_count{0};
    size_t underlying_count{0};
};

// An ExecutionReport and an ExecutionReportView have the same fields, so one function reads either.
template <typename Report> ReportFields fields_of(const Report& report) {
    ReportFields fields;
    fields.order_id = std::string(report.order_id);
    fields.exec_id = std::string(report.exec_id);
    fields.exec_type = static_cast<int>(report.exec_type);
    fields.ord_status = static_cast<int>(report.ord_status);
    fields.symbol = std::string(report.symbol);
    fields.side = static_cast<int>(report.side);
    fields.leaves_qty = std::string(report.leaves_qty);
    fields.cum_qty = std::string(report.cum_qty);
    fields.avg_px = std::string(report.avg_px);
    fields.transact_time = report.transact_time;
    if (report.has_cl_ord_id) {
        fields.cl_ord_id = std::string(report.cl_ord_id);
    }
    if (report.has_orig_cl_ord_id) {
        fields.orig_cl_ord_id = std::string(report.orig_cl_ord_id);
    }
    if (report.has_ord_type) {
        fields.ord_type = static_cast<int>(report.ord_type);
    }
    if (report.has_price) {
        fields.price = std::string(report.price);
    }
    if (report.has_order_qty) {
        fields.order_qty = std::string(report.order_qty);
    }
    if (report.has_time_in_force) {
        fields.time_in_force = static_cast<int>(report.time_in_force);
    }
    if (report.has_expire_time) {
        fields.expire_time = report.expire_time;
    }
    if (report.has_ord_rej_reason) {
        fields.ord_rej_reason = static_cast<int>(report.ord_rej_reason);
    }
    if (report.has_text) {
        fields.text = std::string(report.text);
    }
    if (report.has_stop_px) {
        fields.stop_px = std::string(report.stop_px);
    }
    if (report.has_account) {
        fields.account = std::string(report.account);
    }
    if (report.has_min_qty) {
        fields.min_qty = std::string(report.min_qty);
    }
    if (report.has_max_floor) {
        fields.max_floor = std::string(report.max_floor);
    }
    if (report.has_security_id) {
        fields.security_id = std::string(report.security_id);
    }
    if (report.has_security_id_source) {
        fields.security_id_source = std::string(report.security_id_source);
    }
    if (report.has_ex_destination) {
        fields.ex_destination = std::string(report.ex_destination);
    }
    if (report.has_exec_inst) {
        fields.exec_inst = std::string(report.exec_inst);
    }
    fields.party_count = report.no_party_i_ds.size;
    fields.underlying_count = report.no_underlyings.size;
    return fields;
}

template <typename T> std::string shown(const std::optional<T>& value) {
    return value.has_value() ? fmt::format("{}", *value) : std::string("(absent)");
}

// Each field that differs, as "name: replayed X, WAL Y".
std::vector<std::string> differences(const ReportFields& replayed, const ReportFields& logged) {
    std::vector<std::string> found;
    const auto compare = [&found](const char* name, const auto& left, const auto& right) {
        if (!(left == right)) {
            found.push_back(fmt::format("{}: replayed {}, WAL {}", name, left, right));
        }
    };
    const auto compare_optional = [&found](const char* name, const auto& left, const auto& right) {
        if (!(left == right)) {
            found.push_back(fmt::format("{}: replayed {}, WAL {}", name, shown(left), shown(right)));
        }
    };
    compare("OrderID", replayed.order_id, logged.order_id);
    compare("ExecType", replayed.exec_type, logged.exec_type);
    compare("OrdStatus", replayed.ord_status, logged.ord_status);
    compare("Symbol", replayed.symbol, logged.symbol);
    compare("Side", replayed.side, logged.side);
    compare("LeavesQty", replayed.leaves_qty, logged.leaves_qty);
    compare("CumQty", replayed.cum_qty, logged.cum_qty);
    compare("AvgPx", replayed.avg_px, logged.avg_px);
    compare("TransactTime", replayed.transact_time, logged.transact_time);
    compare_optional("ClOrdID", replayed.cl_ord_id, logged.cl_ord_id);
    compare_optional("OrigClOrdID", replayed.orig_cl_ord_id, logged.orig_cl_ord_id);
    compare_optional("OrdType", replayed.ord_type, logged.ord_type);
    compare_optional("Price", replayed.price, logged.price);
    compare_optional("OrderQty", replayed.order_qty, logged.order_qty);
    compare_optional("TimeInForce", replayed.time_in_force, logged.time_in_force);
    compare_optional("ExpireTime", replayed.expire_time, logged.expire_time);
    compare_optional("OrdRejReason", replayed.ord_rej_reason, logged.ord_rej_reason);
    compare_optional("Text", replayed.text, logged.text);
    compare_optional("StopPx", replayed.stop_px, logged.stop_px);
    compare_optional("Account", replayed.account, logged.account);
    compare_optional("MinQty", replayed.min_qty, logged.min_qty);
    compare_optional("MaxFloor", replayed.max_floor, logged.max_floor);
    compare_optional("SecurityID", replayed.security_id, logged.security_id);
    compare_optional("SecurityIDSource", replayed.security_id_source, logged.security_id_source);
    compare_optional("ExDestination", replayed.ex_destination, logged.ex_destination);
    compare_optional("ExecInst", replayed.exec_inst, logged.exec_inst);
    compare("NoPartyIDs entries", replayed.party_count, logged.party_count);
    compare("NoUnderlyings entries", replayed.underlying_count, logged.underlying_count);
    return found;
}

// A report the state machine produced, and the command it answers.
struct ProducedReport {
    int64_t sequence_number{0};
    ReportFields fields;
};

// A report the WAL holds: the first copy with its ExecID, the command it answers, and how many copies there are.
struct LoggedReport {
    std::optional<int64_t> answers_seq_no;
    int64_t wal_seq_no{0};
    ReportFields fields;
    int copies{0};
    bool matched{false};
};

// Keeps every report the state machine produces. The changes to the book are not needed: the book is compared through
// the reports, which describe every order the engine accepts and every one it cancels.
class RecordingOutputs : public MatchingEngineOutputsInterface {
  public:
    // The report is filed under the command being applied, not the sequence number it is handed with: the reports of a
    // CancelBook command are handed over with 0, for the sequencer to route them by session, and are that command's all
    // the same.
    void send_report(const pubsub_itc_fw_app::ExecutionReport& report, int64_t /*produced_by*/, int64_t /*answers*/,
                     const fix_common::SessionIdentity& /*session*/, ReportIsRepeat /*repeat*/) override {
        produced.push_back(ProducedReport{current_command, fields_of(report)});
    }
    void order_outcome(const fix_common::SessionIdentity& /*session*/, std::string_view /*cl_ord_id*/, pubsub_itc_fw_app::OrderOutcomeKind /*outcome*/,
                       ReportIsRepeat /*repeat*/, int64_t /*sequence_number*/, std::string_view /*orig_cl_ord_id*/) override {}
    void order_accepted() override {}
    void order_refused_for_a_full_book() override {}

    std::vector<ProducedReport> produced;
    // The sequence number of the command being applied, set before each.
    int64_t current_command{0};
};

// The session a command belongs to, as the matching engine works it out from the command's envelope.
fix_common::SessionIdentity session_of(const pubsub_itc_fw_app::WalRecordView& envelope) {
    if (!envelope.has_sender_comp_id || envelope.sender_comp_id.empty()) {
        return fix_common::SessionIdentity{};
    }
    return fix_common::SessionIdentity::make(envelope.sender_comp_id,
                                             envelope.has_origin_gateway_id ? envelope.origin_gateway_id : gateway_ids::default_when_absent);
}

int usage() {
    fmt::print(stderr, "usage: wal_replay_check --wal <directory> --region-capacity <records> --secret-file <file> --work-dir <directory> "
                       "[--engine-reports-after <record> --engine-runs <count>]\n");
    return 2;
}

// The reports engines run on the WAL afterwards added to it: every copy of each, by ExecID, with the command it answers.
struct AddedReport {
    std::vector<ReportFields> copies;
    std::vector<std::optional<int64_t>> answers;
};

// The differences printed in full; past this many, only counted.
constexpr size_t differences_shown = 20;

// A command that cancels many orders is carried out in pieces, so that a running engine deals with its lease and the
// pacing of its reports between them (docs/availability/pacing_the_engines_reports.md, section 7). Here nothing runs
// between them, so the rest are carried out at once, with the same reports one call would give.
void finish_cancel_in_pieces(MatchingEngineStateMachine& machine) {
    while (machine.cancel_under_way()) {
        static_cast<void>(machine.continue_cancel());
    }
}

} // un-named namespace

int main(int argc, char** argv) {
    std::string wal_directory;
    std::string work_directory;
    std::string secret_file;
    int64_t region_capacity = 0;
    int64_t engine_reports_after = -1;
    int64_t engine_runs = 0;
    // std::stol and std::stoll throw a std::logic_error when the text is not a number or is out of range.
    try {
        for (int index = 1; index + 1 < argc; index += 2) {
            const std::string_view option = argv[index];
            if (option == "--wal") {
                wal_directory = argv[index + 1];
            } else if (option == "--work-dir") {
                work_directory = argv[index + 1];
            } else if (option == "--secret-file") {
                secret_file = argv[index + 1];
            } else if (option == "--region-capacity") {
                region_capacity = std::stol(argv[index + 1]);
            } else if (option == "--engine-reports-after") {
                engine_reports_after = std::stoll(argv[index + 1]);
            } else if (option == "--engine-runs") {
                engine_runs = std::stol(argv[index + 1]);
            } else {
                return usage();
            }
        }
    } catch (const std::logic_error& /*error*/) {
        return usage();
    }
    const bool engine_runs_given = engine_reports_after >= 0 || engine_runs > 0;
    if (argc % 2 == 0 || wal_directory.empty() || work_directory.empty() || secret_file.empty() || region_capacity <= 0 ||
        (engine_runs_given && (engine_reports_after < 0 || engine_runs <= 0))) {
        return usage();
    }
    std::optional<ReportIdentifiers> identifiers;
    try {
        identifiers.emplace(ReportIdentifiers::read_secret_file(secret_file));
    } catch (const std::runtime_error& error) {
        fmt::print(stderr, "wal_replay_check: {}\n", error.what());
        return 2;
    }

    const std::filesystem::path region_path = std::filesystem::path(work_directory) / "wal_replay_check.region";
    std::error_code ignored;
    std::filesystem::remove(region_path, ignored);

    // Critical only, which the state machine never logs: what it logs about each command, such as a refusal because the
    // region is full, would bury the comparison, which reports every difference itself.
    pubsub_itc_fw::QuillLogger logger(pubsub_itc_fw::FwLogLevel::Critical);
    RecordingOutputs outputs;
    std::map<std::string, LoggedReport> logged;
    std::map<std::string, AddedReport> added;
    int64_t commands = 0;
    int64_t report_records = 0;
    int64_t undecodable = 0;
    int exit_status = 0;
    {
        OrderBook book;
        book.open(region_path.string(), static_cast<OrderBook::SlotIndex>(region_capacity), static_cast<size_t>(region_capacity));
        MatchingEngineStateMachine machine{book, *identifiers, outputs, logger};
        std::vector<uint8_t> arena_buffer(1U << 20);

        try {
            // The voids first, as the leading sequencer tells an engine of them before its catch-up.
            static_cast<void>(
                pubsub_itc_fw::WalReader::replay(wal_directory, pubsub_itc_fw::WalPosition{}, [&](int64_t record_id, const void* payload, size_t size) {
                    const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(payload, size);
                    if (!contents.has_value() || contents->pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
                        return;
                    }
                    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
                    size_t arena_bytes_needed = 0;
                    size_t bytes_consumed = 0;
                    pubsub_itc_fw_app::WalRecordView envelope{};
                    if (!pubsub_itc_fw_app::decode(envelope, contents->bytes, contents->size, bytes_consumed, arena, arena_bytes_needed) ||
                        envelope.pdu_id != static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id)) {
                        return;
                    }
                    pubsub_itc_fw_app::VoidCommandsView command{};
                    if (!pubsub_itc_fw_app::decode(command, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                        return;
                    }
                    static_cast<void>(machine.learn_void(
                        fix_common::VoidedRange{record_id, command.first_seq_no, command.last_seq_no, command.new_orders_only, command.reason}));
                }));
            static_cast<void>(
                pubsub_itc_fw::WalReader::replay(wal_directory, pubsub_itc_fw::WalPosition{}, [&](int64_t record_id, const void* payload, size_t size) {
                    const std::optional<pubsub_itc_fw::WalEntryContents> contents = pubsub_itc_fw::read_wal_entry_contents(payload, size);
                    if (!contents.has_value() || contents->pdu_id != pubsub_itc_fw_app::WalRecord::message_pdu_id) {
                        return;
                    }
                    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
                    size_t arena_bytes_needed = 0;
                    size_t bytes_consumed = 0;
                    pubsub_itc_fw_app::WalRecordView envelope{};
                    if (!pubsub_itc_fw_app::decode(envelope, contents->bytes, contents->size, bytes_consumed, arena, arena_bytes_needed)) {
                        ++undecodable;
                        return;
                    }
                    const auto inner = static_cast<pubsub_itc_fw_app::PduId::PduIdTag>(envelope.pdu_id);
                    outputs.current_command = record_id;
                    if (envelope.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelBook::message_pdu_id)) {
                        pubsub_itc_fw_app::CancelBookView command{};
                        if (!pubsub_itc_fw_app::decode(command, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        ++commands;
                        static_cast<void>(machine.apply_cancel_book(command.orders_placed_through, record_id, envelope.wall_time_ns,
                                                                    envelope.has_trading_date ? envelope.trading_date : 0, CommandSource::live));
                        finish_cancel_in_pieces(machine);
                    } else if (envelope.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::TechnicalEvent::message_pdu_id)) {
                        pubsub_itc_fw_app::TechnicalEventView event{};
                        if (!pubsub_itc_fw_app::decode(event, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        ++commands;
                        static_cast<void>(machine.apply_technical_event(event, record_id, envelope.wall_time_ns,
                                                                        envelope.has_trading_date ? envelope.trading_date : 0, CommandSource::live));
                        finish_cancel_in_pieces(machine);
                    } else if (envelope.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::VoidCommands::message_pdu_id)) {
                        pubsub_itc_fw_app::VoidCommandsView command{};
                        if (!pubsub_itc_fw_app::decode(command, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        ++commands;
                        static_cast<void>(machine.apply_void_commands(command, record_id, CommandSource::live));
                    } else if (envelope.pdu_id == static_cast<int16_t>(pubsub_itc_fw_app::CancelSessionOrders::message_pdu_id)) {
                        pubsub_itc_fw_app::CancelSessionOrdersView command{};
                        if (!pubsub_itc_fw_app::decode(command, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        ++commands;
                        static_cast<void>(machine.apply_cancel_session_orders(
                            MatchingEngineStateMachine::SessionCancel{fix_common::SessionIdentity::make(command.comp_id, command.gateway_protocol_id),
                                                                      command.orders_placed_through, command.most_orders},
                            record_id, envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0, CommandSource::live));
                        finish_cancel_in_pieces(machine);
                    } else if (inner == pubsub_itc_fw_app::PduId::PduIdTag::NewOrderSingle) {
                        pubsub_itc_fw_app::NewOrderSingleView order{};
                        if (!pubsub_itc_fw_app::decode(order, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        ++commands;
                        machine.apply_new_order(order, record_id, envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0,
                                                session_of(envelope), CommandSource::live);
                    } else if (inner == pubsub_itc_fw_app::PduId::PduIdTag::OrderCancelRequest) {
                        pubsub_itc_fw_app::OrderCancelRequestView cancel{};
                        if (!pubsub_itc_fw_app::decode(cancel, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        ++commands;
                        machine.apply_cancel(cancel, record_id, envelope.wall_time_ns, envelope.has_trading_date ? envelope.trading_date : 0,
                                             session_of(envelope), CommandSource::live);
                    } else if (inner == pubsub_itc_fw_app::PduId::PduIdTag::ExecutionReport) {
                        pubsub_itc_fw_app::ExecutionReportView report{};
                        if (!pubsub_itc_fw_app::decode(report, envelope.payload.data, envelope.payload.size, bytes_consumed, arena, arena_bytes_needed)) {
                            ++undecodable;
                            return;
                        }
                        if (engine_runs_given && record_id > engine_reports_after) {
                            AddedReport& copies = added[std::string(report.exec_id)];
                            copies.copies.push_back(fields_of(report));
                            copies.answers.push_back(envelope.has_answers_seq_no ? std::optional<int64_t>(envelope.answers_seq_no) : std::nullopt);
                            return;
                        }
                        ++report_records;
                        LoggedReport& entry = logged[std::string(report.exec_id)];
                        if (entry.copies++ == 0) {
                            entry.fields = fields_of(report);
                            entry.wal_seq_no = record_id;
                            if (envelope.has_answers_seq_no) {
                                entry.answers_seq_no = envelope.answers_seq_no;
                            }
                        }
                    }
                }));
        } catch (const pubsub_itc_fw::PubSubItcException& error) {
            fmt::print(stderr, "wal_replay_check: could not read the WAL in {}: {}\n", wal_directory, error.what());
            exit_status = 2;
        }
    }
    std::filesystem::remove(region_path, ignored);
    if (exit_status != 0) {
        return exit_status;
    }

    // The last command the WAL holds an answer to. The engine answers commands in the order of their sequence numbers,
    // so commands after it with no answer in the WAL are ones the engine had not answered, or whose answers had not
    // reached the sequencer, when the WAL stops: the venue was stopped with them in flight. That says nothing about
    // whether the engine is deterministic, so they are counted and not failed. A command before it with no answer is a
    // failure, because the engine answered later commands.
    int64_t last_answered = 0;
    for (const auto& [exec_id, entry] : logged) {
        if (entry.answers_seq_no.has_value()) {
            last_answered = std::max(last_answered, *entry.answers_seq_no);
        }
    }
    int64_t unanswered_at_end = 0;
    std::vector<std::string> failures;
    for (const ProducedReport& produced : outputs.produced) {
        const auto found = logged.find(produced.fields.exec_id);
        if (found == logged.end() && produced.sequence_number > last_answered) {
            ++unanswered_at_end;
            continue;
        }
        if (found == logged.end()) {
            failures.push_back(fmt::format("command {}: the replay produced report ExecID={} ({} for ClOrdID={}) and the WAL holds no report with that ExecID",
                                           produced.sequence_number, produced.fields.exec_id, produced.fields.order_id, shown(produced.fields.cl_ord_id)));
            continue;
        }
        LoggedReport& entry = found->second;
        entry.matched = true;
        if (entry.answers_seq_no.has_value() && *entry.answers_seq_no != produced.sequence_number) {
            failures.push_back(fmt::format("command {}: report ExecID={} answers command {} in the WAL", produced.sequence_number, produced.fields.exec_id,
                                           *entry.answers_seq_no));
        }
        for (const std::string& difference : differences(produced.fields, entry.fields)) {
            failures.push_back(fmt::format("command {}: report ExecID={} differs -- {}", produced.sequence_number, produced.fields.exec_id, difference));
        }
    }
    for (const auto& [exec_id, entry] : logged) {
        if (!entry.matched) {
            failures.push_back(fmt::format("command {}: the WAL holds report ExecID={} (record {}) and the replay produced no report with that ExecID",
                                           entry.answers_seq_no.has_value() ? std::to_string(*entry.answers_seq_no) : std::string("(none)"), exec_id,
                                           entry.wal_seq_no));
        }
    }

    // The engines run on the WAL afterwards answer every command, those the WAL's own reports stop before included.
    int64_t engine_copies_compared = 0;
    if (engine_runs_given) {
        std::map<std::string, bool> produced_ids;
        for (const ProducedReport& produced : outputs.produced) {
            produced_ids[produced.fields.exec_id] = true;
            const auto found = added.find(produced.fields.exec_id);
            const size_t copies = found == added.end() ? 0 : found->second.copies.size();
            if (copies != static_cast<size_t>(engine_runs)) {
                failures.push_back(fmt::format("command {}: report ExecID={} was sent {} time(s) by the {} engine run(s) on the WAL, not once by each",
                                               produced.sequence_number, produced.fields.exec_id, copies, engine_runs));
            }
            if (found == added.end()) {
                continue;
            }
            for (size_t copy = 0; copy < copies; ++copy) {
                ++engine_copies_compared;
                const std::optional<int64_t>& answers = found->second.answers[copy];
                if (answers.has_value() && *answers != produced.sequence_number) {
                    failures.push_back(fmt::format("command {}: a copy of report ExecID={} sent by an engine run on the WAL answers command {}",
                                                   produced.sequence_number, produced.fields.exec_id, *answers));
                }
                for (const std::string& difference : differences(produced.fields, found->second.copies[copy])) {
                    failures.push_back(fmt::format("command {}: a copy of report ExecID={} sent by an engine run on the WAL differs -- {}",
                                                   produced.sequence_number, produced.fields.exec_id, difference));
                }
            }
        }
        for (const auto& [exec_id, copies] : added) {
            if (produced_ids.count(exec_id) == 0) {
                failures.push_back(fmt::format("an engine run on the WAL sent report ExecID={} {} time(s), and the replay produced no report with that ExecID",
                                               exec_id, copies.copies.size()));
            }
        }
    }

    int64_t repeated_copies = 0;
    for (const auto& [exec_id, entry] : logged) {
        repeated_copies += entry.copies - 1;
    }
    fmt::print("wal_replay_check: {} command(s) applied; the replay produced {} report(s); the WAL holds {} report record(s), {} distinct, {} repeated "
               "copies; {} record(s) could not be decoded\n",
               commands, outputs.produced.size(), report_records, logged.size(), repeated_copies, undecodable);
    if (unanswered_at_end > 0) {
        fmt::print("wal_replay_check: {} report(s) the replay produced are for commands after command {}, the last the WAL holds an answer to: the WAL "
                   "stops before the engine's answers to them, which were in flight when the venue stopped, and they are not compared\n",
                   unanswered_at_end, last_answered);
    }
    if (engine_runs_given) {
        fmt::print(
            "wal_replay_check: the {} engine run(s) on the WAL added {} report(s) after record {}, {} distinct; {} compared with the replay\n", engine_runs,
            [&added] {
                size_t total = 0;
                for (const auto& [exec_id, copies] : added) {
                    total += copies.copies.size();
                }
                return total;
            }(),
            engine_reports_after, added.size(), engine_copies_compared);
    }
    for (size_t index = 0; index < failures.size() && index < differences_shown; ++index) {
        fmt::print("  {}\n", failures[index]);
    }
    if (failures.size() > differences_shown) {
        fmt::print("  ... and {} more\n", failures.size() - differences_shown);
    }
    if (!failures.empty() || undecodable > 0) {
        fmt::print("wal_replay_check: FAIL -- {} difference(s)\n", failures.size());
        return 1;
    }
    fmt::print("wal_replay_check: PASS -- every report the replay produced is in the WAL as the engine sent it, and every report in the WAL was "
               "produced{}\n",
               engine_runs_given ? "; and each engine run on the WAL sent every one of them, as the replay produced it" : "");
    return 0;
}
