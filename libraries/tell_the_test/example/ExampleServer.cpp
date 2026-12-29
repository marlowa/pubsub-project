// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

// One of a pair of servers, of which only one may be in charge. test_two_servers.py starts both.
//
// The server in charge sends the other a short message ("alive") many times a second. The other takes charge when none
// has come for a while. A real pair needs more than this to be safe when the network fails between them; it is only
// something small to test.
//
// The server tells the test, if a test started it, when it takes charge, and when it first hears from the other server and
// so stands by. Each is one line of code: events.send().

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <string_view>

#include <netinet/in.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <tell_the_test/Messages.hpp>
#include <tell_the_test/SocketEventChannel.hpp>

namespace {

using Clock = std::chrono::steady_clock;

constexpr std::string_view alive{"alive"};
constexpr std::chrono::milliseconds between_messages{20};
constexpr std::chrono::milliseconds silence_allowed{1000};

/// The event: this server took charge. test_two_servers.py has a class with the same number and the same fields.
struct TookCharge {
    static constexpr int16_t message_id = 1;
    std::string server;
    int64_t after_silence_of_ms{0};

    void write_fields(tell_the_test::FieldWriter& writer) const {
        writer.write_string(server);
        writer.write_integer(after_silence_of_ms);
    }
};

/// The event: this server has heard from the other, which is in charge, and so it stands by.
struct StandingBy {
    static constexpr int16_t message_id = 2;
    std::string server;

    void write_fields(tell_the_test::FieldWriter& writer) const {
        writer.write_string(server);
    }
};

/// What the command line says.
struct Settings {
    std::string name;
    uint16_t own_port{0};
    uint16_t other_port{0};
    uint16_t test_port{0}; ///< 0 when no test started the server.
    bool starts_in_charge{false};
};

sockaddr_in loopback(uint16_t port) {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

class ExampleServer {
  public:
    ~ExampleServer() {
        if (socket_ >= 0) {
            close(socket_);
        }
    }

    explicit ExampleServer(const Settings& settings) : settings_(settings), events_(settings.name, 1, "main") {}

    ExampleServer(const ExampleServer&) = delete;
    ExampleServer& operator=(const ExampleServer&) = delete;

    /// Runs until it is killed. Returns only when it cannot start.
    int run() {
        socket_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
        const sockaddr_in own = loopback(settings_.own_port);
        if (socket_ < 0 || bind(socket_, reinterpret_cast<const sockaddr*>(&own), sizeof(own)) != 0) {
            std::cerr << settings_.name << " cannot use port " << settings_.own_port << '\n';
            return EXIT_FAILURE;
        }
        if (settings_.test_port != 0 && !events_.connect_to_test("127.0.0.1", settings_.test_port)) {
            std::cerr << settings_.name << " cannot connect to the test on port " << settings_.test_port << '\n';
            return EXIT_FAILURE;
        }
        last_heard_ = Clock::now();
        if (settings_.starts_in_charge) {
            take_charge(std::chrono::milliseconds{0});
        }
        while (true) {
            go_round_once();
        }
    }

  private:
    void go_round_once() {
        // poll() ignores a descriptor of -1, which is what the channel gives when no test is connected.
        std::array<pollfd, 2> waiting{pollfd{socket_, POLLIN, 0}, pollfd{events_.file_descriptor(), POLLIN, 0}};
        static_cast<void>(poll(waiting.data(), waiting.size(), static_cast<int>(between_messages.count())));
        listen_to_the_other();
        const auto silence = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - last_heard_);
        if (!in_charge_ && silence > silence_allowed) {
            take_charge(silence);
        }
        if (in_charge_) {
            const sockaddr_in other = loopback(settings_.other_port);
            // A message that is lost, or a server that is not there, needs nothing done: the next is sent soon.
            static_cast<void>(sendto(socket_, alive.data(), alive.size(), 0, reinterpret_cast<const sockaddr*>(&other), sizeof(other)));
        }
        // Last, when everything that had arrived has been dealt with, so that the answer "yes, I have told you
        // everything" is true.
        events_.answer_questions();
    }

    void listen_to_the_other() {
        std::array<char, 64> message{};
        // A send to a port that nobody listens on is reported by the next recv(), as ECONNREFUSED. It is not a message.
        while (recv(socket_, message.data(), message.size(), 0) > 0) {
            last_heard_ = Clock::now();
            if (!in_charge_ && !standing_by_) {
                standing_by_ = true;
                events_.send(StandingBy{settings_.name});
            }
        }
    }

    void take_charge(std::chrono::milliseconds silence) {
        in_charge_ = true;
        standing_by_ = false;
        std::cout << settings_.name << " is in charge now" << std::endl; // for people; no test reads it
        events_.send(TookCharge{settings_.name, silence.count()});
    }

    Settings settings_;
    tell_the_test::SocketEventChannel events_;
    int socket_{-1};
    bool in_charge_{false};
    bool standing_by_{false};
    Clock::time_point last_heard_;
};

uint16_t port_from(const char* text) {
    return static_cast<uint16_t>(std::strtoul(text, nullptr, 10));
}

} // un-named namespace

int main(int argc, char** argv) {
    if (argc < 5) {
        std::cerr << "usage: " << argv[0] << " NAME OWN_PORT OTHER_PORT TEST_PORT [--starts-in-charge]\n"
                  << "TEST_PORT is the port a test listens on, or 0 for no test.\n";
        return EXIT_FAILURE;
    }
    Settings settings;
    settings.name = argv[1];
    settings.own_port = port_from(argv[2]);
    settings.other_port = port_from(argv[3]);
    settings.test_port = port_from(argv[4]);
    for (int index = 5; index < argc; ++index) {
        const std::string_view option{argv[index]};
        settings.starts_in_charge = settings.starts_in_charge || option == "--starts-in-charge";
    }
    return ExampleServer(settings).run();
}
