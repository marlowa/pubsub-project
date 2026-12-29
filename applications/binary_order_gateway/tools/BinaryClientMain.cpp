// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// A minimal client for the binary gateway: logs on, sends NewOrderSingles, and prints
// the ExecutionReports that come back. It exists to prove the gateway end to end
// against the real pipeline, and to serve as the reference for what a binary client
// has to do -- which is very little, and that is the point.
//
// It speaks the wire protocol with plain sockets and the generated encode/decode
// functions rather than through the framework, so it also demonstrates that a client
// needs nothing from pubsub_itc_fw beyond the PDU header layout.
//
//   binary_client --host 127.0.0.1 --port 9890 --comp-id LOADCLIENT --orders 5

#include <arpa/inet.h>
#include <asm-generic/socket.h>
#include <endian.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <fmt/format.h> // IWYU pragma: keep

#include <pubsub_itc_fw/BumpAllocator.hpp>
#include <pubsub_itc_fw/PduHeader.hpp>

#include <binary_session.hpp>
#include <fix_orders.hpp>

#include "HeartbeatSender.hpp"
#include "LastReportReceived.hpp"
#include "PossibleRepeatReceived.hpp"

namespace {

using binary_order_gateway::HeartbeatSender;
using binary_order_gateway::LastReportReceived;
using binary_order_gateway::limit_wait_for_gateway;
using binary_order_gateway::seconds_before_silent;
using binary_order_gateway::take_out_of_possible_repeat;

constexpr size_t decode_arena_size = 64 * 1024;

struct Options {
    std::string host{"127.0.0.1"};
    uint16_t port{9890};
    std::string comp_id{"LOADCLIENT"};
    std::string password{"loadclientpassword"};
    std::string target_comp_id{"BINARY-GATEWAY"};
    std::string symbol{"AAPL"};
    int order_count{1};
    // A ClOrdID chosen by the caller rather than generated. Two runs of this tool are two
    // separate connections, so naming the id is what lets the second one refer to an order
    // the first one placed -- which is the only way to test, from outside, that an order
    // outlives the connection that created it.
    std::string cl_ord_id;
    // When not empty, send an OrderCancelRequest for each of these OrigClOrdIDs, in order and
    // without waiting between them, instead of placing orders. Naming several sends a burst on
    // one connection, which is how a test reaches a session's limit on cancels.
    std::vector<std::string> cancel_cl_ord_ids;
    // The order's fields, settable so that a test can send an order the venue must refuse: a
    // Side the protocol does not define, a quantity that is not a number, and so on.
    char side{'1'};
    std::string order_qty{"100"};
    std::string price{"100.00"};
    // How long to wait for each reply, in seconds; 0 waits for ever. A test that sends an order
    // the venue cannot answer needs the client to give up and say so.
    int reply_timeout_seconds{0};
    std::string session_status_request_id;
    // When above 0, stay logged on this many seconds and then leave, sending nothing, rather than placing orders. A test
    // holds a gateway's places for members this way while another member tries to log on.
    int stay_seconds{0};
    // How many seconds to wait after logging on before sending the orders or cancels. A test changes something in the venue
    // meanwhile, such as cutting off the member's reports, which must happen after the logon and before the request.
    int seconds_before_requests{0};
    // Where the last report received is kept between runs (LastReportReceived.hpp); empty keeps nothing.
    std::string last_report_directory;
    // How many seconds either side may send nothing before it sends a Heartbeat, asked for in the Logon. Sent as given, even when the
    // gateway must refuse it.
    int heartbeat_interval_seconds{30};
};

/**
 * @brief What the command line asks for: a run, the usage alone, or nothing it can do.
 */
enum class CommandLine : uint8_t {
    Run,      ///< The options are valid: connect and do what they ask.
    HelpOnly, ///< --help was given: the usage has been printed, and nothing else is to be done.
    Invalid   ///< An option was not recognised: the usage has been printed.
};

/**
 * @brief Reads the command line into @p options, printing the usage when --help is given or an option is not
 *        recognised.
 *
 * @return CommandLine::Run when the options are valid, CommandLine::HelpOnly when --help was given, and
 *         CommandLine::Invalid otherwise.
 */
CommandLine parse_options(int argc, char** argv, Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string_view argument(argv[index]);
        const bool has_value = index + 1 < argc;
        if (argument == "--host" && has_value) {
            options.host = argv[++index];
        } else if (argument == "--port" && has_value) {
            options.port = static_cast<uint16_t>(std::stoi(argv[++index]));
        } else if (argument == "--comp-id" && has_value) {
            options.comp_id = argv[++index];
        } else if (argument == "--password" && has_value) {
            options.password = argv[++index];
        } else if (argument == "--target-comp-id" && has_value) {
            options.target_comp_id = argv[++index];
        } else if (argument == "--symbol" && has_value) {
            options.symbol = argv[++index];
        } else if (argument == "--orders" && has_value) {
            options.order_count = std::stoi(argv[++index]);
        } else if (argument == "--cl-ord-id" && has_value) {
            options.cl_ord_id = argv[++index];
        } else if (argument == "--cancel" && has_value) {
            options.cancel_cl_ord_ids.emplace_back(argv[++index]);
        } else if (argument == "--side" && has_value && std::string_view(argv[index + 1]).size() == 1) {
            options.side = argv[++index][0];
        } else if (argument == "--order-qty" && has_value) {
            options.order_qty = argv[++index];
        } else if (argument == "--price" && has_value) {
            options.price = argv[++index];
        } else if (argument == "--session-status" && has_value) {
            options.session_status_request_id = argv[++index];
        } else if (argument == "--reply-timeout" && has_value) {
            options.reply_timeout_seconds = std::stoi(argv[++index]);
        } else if (argument == "--last-report-directory" && has_value) {
            options.last_report_directory = argv[++index];
        } else if (argument == "--heartbeat-interval" && has_value) {
            options.heartbeat_interval_seconds = std::stoi(argv[++index]);
        } else if (argument == "--stay-seconds" && has_value) {
            options.stay_seconds = std::stoi(argv[++index]);
        } else if (argument == "--seconds-before-requests" && has_value) {
            options.seconds_before_requests = std::stoi(argv[++index]);
        } else {
            fmt::print("usage: {} [--host H] [--port P] [--comp-id ID] [--password P]\n", argv[0]);
            fmt::print("          [--target-comp-id ID] [--symbol SYM] [--orders N]\n");
            fmt::print("          [--cl-ord-id ID] [--cancel ORIG-CL-ORD-ID]\n");
            fmt::print("          [--side C] [--order-qty Q] [--price P] [--reply-timeout S]\n");
            fmt::print("          [--session-status REQUEST-ID] [--stay-seconds S]\n");
            fmt::print("          [--seconds-before-requests S] [--last-report-directory DIRECTORY]\n");
            fmt::print("          [--heartbeat-interval S]\n");
            fmt::print("\n");
            fmt::print("  --cl-ord-id  use this ClOrdID instead of a generated one, so a later\n");
            fmt::print("               run on a new connection can refer to the same order\n");
            fmt::print("  --cancel     send an OrderCancelRequest for this OrigClOrdID rather\n");
            fmt::print("               than placing an order; give it more than once to send\n");
            fmt::print("               several cancels at once on one connection\n");
            fmt::print("  --side, --order-qty, --price\n");
            fmt::print("               the order's fields, sent as given even when invalid, so a\n");
            fmt::print("               test can check what the venue refuses (default 1, 100, 100.00)\n");
            fmt::print("  --session-status\n");
            fmt::print("               ask what the venue is doing (TradingSessionStatusRequest) with\n");
            fmt::print("               this request id, print the answer, and exit, rather than\n");
            fmt::print("               placing orders\n");
            fmt::print("  --reply-timeout\n");
            fmt::print("               give up waiting for a reply after this many seconds and\n");
            fmt::print("               exit with status 3 (default: wait for ever)\n");
            fmt::print("  --stay-seconds\n");
            fmt::print("               stay logged on this many seconds, sending nothing and printing\n");
            fmt::print("               every report the gateway sends meanwhile, and then\n");
            fmt::print("               leave, rather than placing orders\n");
            fmt::print("  --seconds-before-requests\n");
            fmt::print("               wait this many seconds after logging on before sending the\n");
            fmt::print("               orders or cancels\n");
            fmt::print("  --last-report-directory\n");
            fmt::print("               keep the last report received, for each comp id, in a file in this\n");
            fmt::print("               directory, and give it at the next logon; without it, every\n");
            fmt::print("               logon is sent all the day's reports for the comp id\n");
            fmt::print("  --heartbeat-interval\n");
            fmt::print("               the heartbeat interval to ask for in the Logon, in seconds\n");
            fmt::print("               (default 30). A Heartbeat is sent once in each, and the\n");
            fmt::print("               gateway is taken to have gone if nothing at all arrives from\n");
            fmt::print("               it for more than twice as long\n");
            return argument == "--help" ? CommandLine::HelpOnly : CommandLine::Invalid;
        }
    }
    return CommandLine::Run;
}

int connect_to_gateway(const Options& options) {
    const int socket_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (socket_fd < 0) {
        std::perror("socket");
        return -1;
    }

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(options.port);
    if (::inet_pton(AF_INET, options.host.c_str(), &address.sin_addr) != 1) {
        fmt::print("bad host address '{}'\n", options.host);
        ::close(socket_fd);
        return -1;
    }
    if (::connect(socket_fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        std::perror("connect");
        ::close(socket_fd);
        return -1;
    }

    const int no_delay = 1;
    ::setsockopt(socket_fd, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));
    if (options.reply_timeout_seconds > 0) {
        timeval timeout{};
        timeout.tv_sec = options.reply_timeout_seconds;
        ::setsockopt(socket_fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    }
    return socket_fd;
}

bool write_fully(int socket_fd, const uint8_t* data, size_t size) {
    // The heartbeats are sent on a thread of their own, and must not land in the middle of an order.
    static std::mutex one_message_at_a_time;
    const std::lock_guard<std::mutex> guard(one_message_at_a_time);
    size_t sent = 0;
    while (sent < size) {
        const ssize_t written = ::send(socket_fd, data + sent, size - sent, MSG_NOSIGNAL);
        if (written <= 0) {
            return false;
        }
        sent += static_cast<size_t>(written);
    }
    return true;
}

bool read_fully(int socket_fd, uint8_t* data, size_t size) {
    size_t received = 0;
    while (received < size) {
        const ssize_t got = ::recv(socket_fd, data + received, size - received, 0);
        if (got <= 0) {
            return false;
        }
        received += static_cast<size_t>(got);
    }
    return true;
}

/** @brief Frames a message behind a PduHeader and writes it to the socket. */
template <typename MessageType> bool send_pdu(int socket_fd, int16_t pdu_id, const MessageType& message) {
    // Measuring pass. Its return value is deliberately ignored: a zero-size buffer is
    // reported as too small, but bytes_needed is set regardless, which is the whole
    // point of the call. Only the second pass, into a right-sized buffer, can fail
    // meaningfully.
    size_t bytes_written = 0;
    size_t bytes_needed = 0;
    static_cast<void>(encode(message, nullptr, 0, bytes_written, bytes_needed));
    if (bytes_needed == 0) {
        return false;
    }

    std::vector<uint8_t> frame(sizeof(pubsub_itc_fw::PduHeader) + bytes_needed);
    auto* header = reinterpret_cast<pubsub_itc_fw::PduHeader*>(frame.data());
    header->byte_count = htonl(static_cast<uint32_t>(bytes_needed));
    header->pdu_id = static_cast<int16_t>(htons(static_cast<uint16_t>(pdu_id)));
    header->version = 1;
    header->filler_a = 0;
    header->seq_no = 0;
    header->canary = htonl(pubsub_itc_fw::pdu_canary_value);
    header->filler_b = 0;

    if (!encode(message, frame.data() + sizeof(pubsub_itc_fw::PduHeader), bytes_needed, bytes_written, bytes_needed)) {
        return false;
    }
    return write_fully(socket_fd, frame.data(), frame.size());
}

/**
 * @brief Reads one framed PDU, returning its id and leaving the payload in @p payload, and notes it in @p last_report.
 *
 * A report that comes inside a PossibleRepeat message is taken out of it, and @p possible_repeat says that it did. Fails with errno
 * EAGAIN when nothing arrives within the time limit_wait_for_gateway set.
 */
bool receive_one_pdu(int socket_fd, int16_t& pdu_id, int64_t& seq_no, bool& possible_repeat, std::vector<uint8_t>& payload, LastReportReceived& last_report) {
    pubsub_itc_fw::PduHeader header{};
    if (!read_fully(socket_fd, reinterpret_cast<uint8_t*>(&header), sizeof(header))) {
        return false;
    }
    if (ntohl(header.canary) != pubsub_itc_fw::pdu_canary_value) {
        fmt::print("bad canary in PDU header -- stream is out of sync\n");
        return false;
    }
    pdu_id = static_cast<int16_t>(ntohs(static_cast<uint16_t>(header.pdu_id)));
    seq_no = static_cast<int64_t>(be64toh(static_cast<uint64_t>(header.seq_no)));
    payload.resize(ntohl(header.byte_count));
    if (!payload.empty() && !read_fully(socket_fd, payload.data(), payload.size())) {
        return false;
    }
    possible_repeat = take_out_of_possible_repeat(pdu_id, payload);
    last_report.note(pdu_id, seq_no, payload);
    return true;
}

/**
 * @brief Reads the next PDU that is not a Heartbeat, as receive_one_pdu does.
 *
 * With a reply timeout, Heartbeats do not extend it: the call fails with errno EAGAIN once @p reply_timeout_seconds have passed with
 * nothing else. 0 waits for as long as the gateway shows that it is there.
 */
bool receive_pdu(int socket_fd, int16_t& pdu_id, int64_t& seq_no, bool& possible_repeat, std::vector<uint8_t>& payload, LastReportReceived& last_report,
                 int reply_timeout_seconds) {
    const auto started = std::chrono::steady_clock::now();
    while (receive_one_pdu(socket_fd, pdu_id, seq_no, possible_repeat, payload, last_report)) {
        if (pdu_id != pubsub_itc_fw_app::Heartbeat::message_pdu_id) {
            return true;
        }
        if (reply_timeout_seconds > 0 && std::chrono::steady_clock::now() - started >= std::chrono::seconds{reply_timeout_seconds}) {
            errno = EAGAIN;
            return false;
        }
    }
    return false;
}

/// What came back for one cancel.
enum class CancelOutcome : uint8_t { Cancelled, Refused, Failed };

/**
 * @brief Decodes and prints one reply to a cancel: an ExecutionReport, an OrderCancelReject from the matching engine, or a
 *        RequestRefused from the gateway.
 *
 * Only an ExecutionReport whose status is not Rejected counts as the order being cancelled. A RequestRefused and an
 * OrderCancelReject both mean the venue did not cancel it.
 */
CancelOutcome print_cancel_reply(int16_t pdu_id, int64_t seq_no, bool possible_repeat, const std::vector<uint8_t>& payload,
                                 std::vector<uint8_t>& arena_buffer) {
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    if (pdu_id == pubsub_itc_fw_app::RequestRefused::message_pdu_id) {
        pubsub_itc_fw_app::RequestRefusedView refused{};
        if (!pubsub_itc_fw_app::decode(refused, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
            fmt::print("failed to decode RequestRefused\n");
            return CancelOutcome::Failed;
        }
        fmt::print("RequestRefused seq={} ClOrdID={} RefusedPduId={} Reason={} Field={} Text={}\n", seq_no, refused.cl_ord_id, refused.refused_pdu_id,
                   static_cast<int>(refused.reason), refused.has_field ? refused.field : std::string_view(), refused.text);
        return CancelOutcome::Refused;
    }
    if (pdu_id == pubsub_itc_fw_app::OrderCancelReject::message_pdu_id) {
        pubsub_itc_fw_app::OrderCancelRejectView reject{};
        if (!pubsub_itc_fw_app::decode(reject, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
            fmt::print("failed to decode OrderCancelReject\n");
            return CancelOutcome::Failed;
        }
        fmt::print("OrderCancelReject seq={} PossibleRepeat={} ClOrdID={} OrigClOrdID={} OrdStatus={} CxlRejReason={} Text={}\n", seq_no,
                   possible_repeat ? "yes" : "no", reject.cl_ord_id, reject.orig_cl_ord_id, pubsub_itc_fw_app::to_string(reject.ord_status),
                   reject.has_cxl_rej_reason ? static_cast<int>(reject.cxl_rej_reason) : -1, reject.has_text ? reject.text : std::string_view());
        return CancelOutcome::Refused;
    }
    pubsub_itc_fw_app::ExecutionReportView report{};
    if (pdu_id != pubsub_itc_fw_app::ExecutionReport::message_pdu_id ||
        !pubsub_itc_fw_app::decode(report, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
        fmt::print("unexpected reply to the cancel: PDU id {}\n", pdu_id);
        return CancelOutcome::Failed;
    }
    // The same layout as an order's report, so one parser reads both.
    fmt::print("ExecutionReport seq={} PossibleRepeat={} ClOrdID={} OrderID={} OrdStatus={} ExecType={} Symbol={} OrdRejReason={} Text={}\n", seq_no,
               possible_repeat ? "yes" : "no", report.cl_ord_id, report.order_id, pubsub_itc_fw_app::to_string(report.ord_status),
               pubsub_itc_fw_app::to_string(report.exec_type), report.symbol, report.has_ord_rej_reason ? static_cast<int>(report.ord_rej_reason) : -1,
               report.has_text ? report.text : std::string_view());
    return report.ord_status == pubsub_itc_fw_app::OrdStatus::Rejected ? CancelOutcome::Refused : CancelOutcome::Cancelled;
}

/**
 * @brief Prints a Logout, which the gateway sends every logged-on member at the end of the trading day, before its
 *        connection closes.
 * @return Whether the PDU was one.
 */
bool print_if_logout(int16_t pdu_id, int64_t seq_no, const std::vector<uint8_t>& payload, std::vector<uint8_t>& arena_buffer) {
    if (pdu_id != pubsub_itc_fw_app::Logout::message_pdu_id) {
        return false;
    }
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::LogoutView logout{};
    if (!pubsub_itc_fw_app::decode(logout, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
        fmt::print("failed to decode Logout\n");
        return true;
    }
    fmt::print("Logout seq={} Text={}\n", seq_no, logout.text);
    return true;
}

/**
 * @brief Prints a TradingSessionStatus, which the gateway sends unasked when the member logs on and whenever what the venue
 *        is doing changes, as well as in answer to a request.
 * @return Whether the PDU was one; if it was, the request id it answers, empty when it was unasked, is put in
 *         @p request_id.
 */
bool print_if_session_status(int16_t pdu_id, int64_t seq_no, const std::vector<uint8_t>& payload, std::vector<uint8_t>& arena_buffer, std::string& request_id) {
    if (pdu_id != pubsub_itc_fw_app::TradingSessionStatus::message_pdu_id) {
        return false;
    }
    pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
    size_t bytes_consumed = 0;
    size_t arena_bytes_needed = 0;
    pubsub_itc_fw_app::TradingSessionStatusView status{};
    if (!pubsub_itc_fw_app::decode(status, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
        fmt::print("failed to decode TradingSessionStatus\n");
        request_id.clear();
        return true;
    }
    request_id = status.has_request_id ? std::string(status.request_id) : std::string();
    // Text comes last because it contains spaces.
    fmt::print("TradingSessionStatus seq={} State={} DayStarted={} TradingDay={} Phase={} Halted={} Unsolicited={} RequestId={} Text={}\n", seq_no,
               pubsub_itc_fw_app::to_string(status.state), status.day_started ? "Y" : "N", status.trading_day, status.phase, status.halted ? "Y" : "N",
               status.unsolicited ? "Y" : "N", request_id.empty() ? "-" : request_id, status.text);
    return true;
}

/**
 * @brief Stays logged on for @p seconds, sending nothing, and prints every message the gateway sends meanwhile: the
 *        reports a member is sent unasked when it logs on, those produced while it had no connection among them.
 *
 * Each message is waited for with poll() first, so that the time running out can never leave a message half read.
 * @return 0 when the time is up, 1 if the connection closed or a message could not be read.
 */
int stay_and_print(int socket_fd, int seconds, std::vector<uint8_t>& arena_buffer, LastReportReceived& last_report) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    std::vector<uint8_t> payload;
    int16_t pdu_id = 0;
    int64_t seq_no = 0;
    bool possible_repeat = false;
    std::string request_id;
    while (true) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (remaining.count() <= 0) {
            return 0;
        }
        pollfd readable{socket_fd, POLLIN, 0};
        const int ready = ::poll(&readable, 1, static_cast<int>(remaining.count()));
        if (ready == 0) {
            return 0;
        }
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            std::perror("poll");
            return 1;
        }
        // One message only, a Heartbeat included, because poll() has said that one has arrived and not that another will.
        if (!receive_one_pdu(socket_fd, pdu_id, seq_no, possible_repeat, payload, last_report)) {
            fmt::print("connection closed while staying logged on\n");
            return 1;
        }
        if (pdu_id == pubsub_itc_fw_app::Heartbeat::message_pdu_id) {
            fmt::print("Heartbeat\n");
            continue;
        }
        if (print_if_logout(pdu_id, seq_no, payload, arena_buffer) || print_if_session_status(pdu_id, seq_no, payload, arena_buffer, request_id)) {
            continue;
        }
        if (pdu_id == pubsub_itc_fw_app::ExecutionReport::message_pdu_id || pdu_id == pubsub_itc_fw_app::OrderCancelReject::message_pdu_id ||
            pdu_id == pubsub_itc_fw_app::RequestRefused::message_pdu_id) {
            static_cast<void>(print_cancel_reply(pdu_id, seq_no, possible_repeat, payload, arena_buffer));
            continue;
        }
        fmt::print("unexpected PDU id {}\n", pdu_id);
    }
}

int64_t now_nanoseconds() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

} // namespaces

namespace {

int trade(const Options& options, LastReportReceived& last_report) {
    const int socket_fd = connect_to_gateway(options);
    if (socket_fd < 0) {
        return 1;
    }
    fmt::print("connected to {}:{}\n", options.host, options.port);

    std::vector<uint8_t> arena_buffer(decode_arena_size);
    std::vector<uint8_t> payload;
    int16_t pdu_id = 0;
    int64_t seq_no = 0;
    bool possible_repeat = false;

    pubsub_itc_fw_app::Logon logon{};
    logon.comp_id = options.comp_id;
    logon.password = options.password;
    logon.target_comp_id = options.target_comp_id;
    logon.heartbeat_interval_seconds = options.heartbeat_interval_seconds;
    last_report.put_in(logon);
    if (!send_pdu(socket_fd, pubsub_itc_fw_app::Logon::message_pdu_id, logon)) {
        fmt::print("failed to send Logon\n");
        ::close(socket_fd);
        return 1;
    }

    if (!receive_pdu(socket_fd, pdu_id, seq_no, possible_repeat, payload, last_report, options.reply_timeout_seconds) ||
        pdu_id != pubsub_itc_fw_app::LogonAck::message_pdu_id) {
        fmt::print("did not get a LogonAck (pdu_id={})\n", pdu_id);
        ::close(socket_fd);
        return 1;
    }
    {
        pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
        size_t bytes_consumed = 0;
        size_t arena_bytes_needed = 0;
        pubsub_itc_fw_app::LogonAckView ack{};
        if (!pubsub_itc_fw_app::decode(ack, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
            fmt::print("failed to decode LogonAck\n");
            ::close(socket_fd);
            return 1;
        }
        if (ack.outcome != pubsub_itc_fw_app::LogonOutcome::Accepted) {
            fmt::print("logon refused: {} ({})\n", pubsub_itc_fw_app::to_string(ack.outcome), ack.has_text ? std::string(ack.text) : std::string("no detail"));
            ::close(socket_fd);
            return 1;
        }
    }
    fmt::print("logged on as '{}'\n", options.comp_id);
    const HeartbeatSender heartbeats(options.heartbeat_interval_seconds, [socket_fd](const pubsub_itc_fw_app::Heartbeat& heartbeat) {
        // One that cannot be sent means the connection has gone, which the thread that reads from it finds out.
        static_cast<void>(send_pdu(socket_fd, pubsub_itc_fw_app::Heartbeat::message_pdu_id, heartbeat));
    });
    if (options.reply_timeout_seconds == 0) {
        limit_wait_for_gateway(socket_fd, seconds_before_silent(options.heartbeat_interval_seconds));
    }
    std::string session_status_request_id;

    // Stay mode: hold the logon for a while, sending nothing, printing what the gateway sends, and leave. What has been
    // printed is flushed first, so that a program reading this one's output through a pipe learns at once that it has
    // logged on, not when it leaves.
    if (options.stay_seconds > 0) {
        std::fflush(stdout); // NOLINT(cert-err33-c) -- a tool printing progress has nothing better to do if its standard output cannot be flushed
        const int stayed = stay_and_print(socket_fd, options.stay_seconds, arena_buffer, last_report);
        ::close(socket_fd);
        fmt::print("done\n");
        return stayed;
    }

    // Session status mode: ask what the venue is doing, print every TradingSessionStatus until the answer, and exit.
    if (!options.session_status_request_id.empty()) {
        pubsub_itc_fw_app::TradingSessionStatusRequest request{};
        request.request_id = options.session_status_request_id;
        if (!send_pdu(socket_fd, pubsub_itc_fw_app::TradingSessionStatusRequest::message_pdu_id, request)) {
            fmt::print("failed to send TradingSessionStatusRequest\n");
            ::close(socket_fd);
            return 1;
        }
        fmt::print("sent TradingSessionStatusRequest RequestId={}\n", options.session_status_request_id);
        while (true) {
            if (!receive_pdu(socket_fd, pdu_id, seq_no, possible_repeat, payload, last_report, options.reply_timeout_seconds)) {
                const bool timed_out = errno == EAGAIN || errno == EWOULDBLOCK;
                fmt::print(timed_out ? "no answer to the TradingSessionStatusRequest within the reply timeout\n" : "connection closed with no answer\n");
                ::close(socket_fd);
                return timed_out ? 3 : 1;
            }
            if (print_if_logout(pdu_id, seq_no, payload, arena_buffer)) {
                continue;
            }
            if (!print_if_session_status(pdu_id, seq_no, payload, arena_buffer, session_status_request_id)) {
                fmt::print("unexpected PDU id {}\n", pdu_id);
                continue;
            }
            if (session_status_request_id == options.session_status_request_id) {
                ::close(socket_fd);
                fmt::print("done\n");
                return 0;
            }
        }
    }

    if (options.seconds_before_requests > 0) {
        // Flushed so that a program reading this one's output through a pipe learns at once that it has logged on.
        std::fflush(stdout); // NOLINT(cert-err33-c) -- a tool printing progress has nothing better to do if its standard output cannot be flushed
        std::this_thread::sleep_for(std::chrono::seconds{options.seconds_before_requests});
    }

    // Cancel mode: refer to an order by ClOrdID and say nothing about where it was placed.
    // The venue is expected to find it from this session's identity, which is the same
    // whichever connection -- or gateway instance -- this tool is run against.
    if (!options.cancel_cl_ord_ids.empty()) {
        // Every cancel is sent before any reply is read, so that a burst reaches the gateway
        // within the same second. The first cancel's ClOrdID is the OrigClOrdID followed by
        // "-CANCEL"; each later one adds its position, so that no two share a ClOrdID.
        for (size_t position = 0; position < options.cancel_cl_ord_ids.size(); ++position) {
            const std::string& orig_cl_ord_id = options.cancel_cl_ord_ids[position];
            const std::string cancel_cl_ord_id = orig_cl_ord_id + "-CANCEL" + (position == 0 ? std::string() : "-" + std::to_string(position + 1));
            pubsub_itc_fw_app::OrderCancelRequest cancel{};
            cancel.cl_ord_id = cancel_cl_ord_id;
            cancel.orig_cl_ord_id = orig_cl_ord_id;
            cancel.side = static_cast<pubsub_itc_fw_app::Side>(options.side);
            cancel.symbol = options.symbol;
            cancel.transact_time = now_nanoseconds();

            if (!send_pdu(socket_fd, pubsub_itc_fw_app::OrderCancelRequest::message_pdu_id, cancel)) {
                fmt::print("failed to send OrderCancelRequest\n");
                ::close(socket_fd);
                return 1;
            }
            fmt::print("sent OrderCancelRequest ClOrdID={} OrigClOrdID={}\n", cancel_cl_ord_id, orig_cl_ord_id);
        }

        // The run succeeds only if every order was cancelled. A refused or rejected cancel is a
        // failed run: for a reconnected session it means the venue could not find the order,
        // which is exactly the defect this mode exists to detect.
        bool every_order_cancelled = true;
        for (size_t received = 0; received < options.cancel_cl_ord_ids.size(); ++received) {
            if (!receive_pdu(socket_fd, pdu_id, seq_no, possible_repeat, payload, last_report, options.reply_timeout_seconds)) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    fmt::print("no reply to the cancel within {}s, after {} repl{}\n", options.reply_timeout_seconds, received, received == 1 ? "y" : "ies");
                    ::close(socket_fd);
                    return 3;
                }
                fmt::print("connection closed with no reply to the cancel\n");
                ::close(socket_fd);
                return 1;
            }
            // Sent unasked at logon and on each change: printed, and not counted as a reply.
            if (print_if_logout(pdu_id, seq_no, payload, arena_buffer) ||
                print_if_session_status(pdu_id, seq_no, payload, arena_buffer, session_status_request_id)) {
                --received;
                continue;
            }
            const CancelOutcome outcome = print_cancel_reply(pdu_id, seq_no, possible_repeat, payload, arena_buffer);
            if (outcome == CancelOutcome::Failed) {
                ::close(socket_fd);
                return 1;
            }
            every_order_cancelled = every_order_cancelled && outcome == CancelOutcome::Cancelled;
        }
        ::close(socket_fd);
        fmt::print("done\n");
        return every_order_cancelled ? 0 : 1;
    }

    for (int order = 0; order < options.order_count; ++order) {
        const std::string cl_ord_id =
            options.cl_ord_id.empty() ? options.comp_id + "-" + std::to_string(now_nanoseconds()) + "-" + std::to_string(order) : options.cl_ord_id;

        pubsub_itc_fw_app::NewOrderSingle order_message{};
        order_message.cl_ord_id = cl_ord_id;
        order_message.side = static_cast<pubsub_itc_fw_app::Side>(options.side);
        order_message.symbol = options.symbol;
        order_message.ord_type = pubsub_itc_fw_app::OrdType::Limit;
        order_message.transact_time = now_nanoseconds();
        order_message.order_qty = options.order_qty;
        order_message.has_price = true;
        order_message.price = options.price;

        if (!send_pdu(socket_fd, pubsub_itc_fw_app::NewOrderSingle::message_pdu_id, order_message)) {
            fmt::print("failed to send NewOrderSingle\n");
            ::close(socket_fd);
            return 1;
        }
        fmt::print("sent NewOrderSingle ClOrdID={}\n", cl_ord_id);
    }

    for (int received = 0; received < options.order_count; ++received) {
        if (!receive_pdu(socket_fd, pdu_id, seq_no, possible_repeat, payload, last_report, options.reply_timeout_seconds)) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                fmt::print("no further reply within {}s, after {} execution report(s)\n", options.reply_timeout_seconds, received);
                ::close(socket_fd);
                return 3;
            }
            fmt::print("connection closed after {} execution report(s)\n", received);
            ::close(socket_fd);
            return 1;
        }
        // Sent unasked at logon and on each change: printed, and not counted as a reply.
        if (print_if_logout(pdu_id, seq_no, payload, arena_buffer) ||
            print_if_session_status(pdu_id, seq_no, payload, arena_buffer, session_status_request_id)) {
            --received;
            continue;
        }
        if (pdu_id != pubsub_itc_fw_app::ExecutionReport::message_pdu_id) {
            fmt::print("unexpected PDU id {}\n", pdu_id);
            continue;
        }

        pubsub_itc_fw::BumpAllocator arena(arena_buffer.data(), arena_buffer.size());
        size_t bytes_consumed = 0;
        size_t arena_bytes_needed = 0;
        pubsub_itc_fw_app::ExecutionReportView report{};
        if (!pubsub_itc_fw_app::decode(report, payload.data(), payload.size(), bytes_consumed, arena, arena_bytes_needed)) {
            fmt::print("failed to decode ExecutionReport\n");
            continue;
        }
        fmt::print("ExecutionReport seq={} PossibleRepeat={} ClOrdID={} OrderID={} OrdStatus={} ExecType={} Symbol={} OrdRejReason={} Text={}\n", seq_no,
                   possible_repeat ? "yes" : "no", std::string_view(report.cl_ord_id.data(), report.cl_ord_id.size()), report.order_id,
                   pubsub_itc_fw_app::to_string(report.ord_status), pubsub_itc_fw_app::to_string(report.exec_type),
                   std::string_view(report.symbol.data(), report.symbol.size()), report.has_ord_rej_reason ? static_cast<int>(report.ord_rej_reason) : -1,
                   report.has_text ? report.text : std::string_view());
    }

    ::close(socket_fd);
    fmt::print("done\n");
    return 0;
}

int run_program(int argc, char** argv) {
    Options options;
    const CommandLine command_line = parse_options(argc, argv, options);
    if (command_line == CommandLine::HelpOnly) {
        return 0;
    }
    if (command_line == CommandLine::Invalid) {
        return 2;
    }
    LastReportReceived last_report(options.last_report_directory, options.comp_id);
    const int result = trade(options, last_report);
    // However the run ended, what was received was received.
    return last_report.save() ? result : 1;
}

} // namespaces

int main(int argc, char** argv) {
    try {
        return run_program(argc, argv);
    } catch (const std::exception& error) {
        std::cerr << "BinaryClient: fatal exception: " << error.what() << "\n";
        return 1;
    } catch (...) {
        std::cerr << "BinaryClient: unknown fatal exception\n";
        return 1;
    }
}
