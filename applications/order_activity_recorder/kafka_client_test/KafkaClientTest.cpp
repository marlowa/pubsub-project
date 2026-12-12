// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

/*
The program scripts/kafka_client_test.py runs to find out whether librdkafka, with a given set of settings, can lose
the order activity recorder's events. The script compiles it, starts Kafka, disturbs Kafka while this program publishes,
and decides from its output whether each test passed. Section 12.2 of docs/pubsub/oar_external_stream.md gives the results.

It does one of three things:

  publish   publish events numbered from 1, recovering from failures as the recorder is designed to
  check     read the whole topic as a consumer does, and report how many events were lost
  last      find the number of the last event stored, as the recorder does to find its position

Each setting is given as --name=value, with the names in apply_setting() below. The answers are written to stdout as
name=value pairs. The exit status is 0 when the program did what it was asked, whether or not events were lost, 3 when
Kafka did not answer "last" or "check", and 2 for anything else.
*/

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <functional>
#include <map>
#include <stdexcept>
#include <string>

#include <fmt/format.h>

#include "EventPublisher.hpp"
#include "TestSettings.hpp"
#include "TopicReader.hpp"

namespace kafka_client_test {
namespace {

constexpr int kafka_did_not_answer = 3;

void apply_setting(TestSettings& settings, const std::string& argument) {
    const std::map<std::string, std::string*> texts{{"brokers", &settings.brokers},
                                                    {"topic", &settings.topic},
                                                    {"enable-gapless-guarantee", &settings.enable_gapless_guarantee},
                                                    {"max-in-flight", &settings.max_in_flight},
                                                    {"linger-ms", &settings.linger_ms},
                                                    {"batch-num-messages", &settings.batch_num_messages},
                                                    {"batch-size", &settings.batch_size},
                                                    {"socket-timeout-ms", &settings.socket_timeout_ms},
                                                    {"topic-metadata-refresh-interval-ms", &settings.topic_metadata_refresh_interval_ms}};
    const std::map<std::string, int64_t*> numbers{
        {"count", &settings.count}, {"rate", &settings.rate}, {"event-size", &settings.event_size}, {"oversized-event", &settings.oversized_event}};
    const std::map<std::string, std::chrono::milliseconds*> durations{{"library-limit-ms", &settings.library_limit},
                                                                      {"own-limit-ms", &settings.own_limit},
                                                                      {"reaction-delay-ms", &settings.reaction_delay},
                                                                      {"retry-delay-ms", &settings.retry_delay}};
    const size_t equals = argument.find('=');
    if (argument.rfind("--", 0) != 0 || equals == std::string::npos) {
        throw std::runtime_error(fmt::format("expected --name=value, not '{}'", argument));
    }
    const std::string name = argument.substr(2, equals - 2);
    const std::string value = argument.substr(equals + 1);
    if (texts.count(name) != 0) {
        *texts.at(name) = value;
    } else if (numbers.count(name) != 0) {
        *numbers.at(name) = std::stoll(value);
    } else if (durations.count(name) != 0) {
        *durations.at(name) = std::chrono::milliseconds(std::stoll(value));
    } else {
        throw std::runtime_error(fmt::format("there is no setting called '{}'", name));
    }
}

int publish(const TestSettings& settings) {
    EventPublisher publisher(settings);
    publisher.run();
    fmt::print("producers_replaced={}\n", publisher.producers_replaced());
    return 0;
}

int check(const TestSettings& settings) {
    const auto [contents, error] = TopicReader(settings).read_whole_topic();
    if (!error.empty()) {
        fmt::print(stderr, "{}\n", error);
        return kafka_did_not_answer;
    }
    fmt::print("lost={} gaps={} stored={} repeats={}\n", contents.lost, contents.gaps, contents.stored, contents.repeats);
    return 0;
}

int last(const TestSettings& settings) {
    const auto [number, error] = TopicReader(settings).last_stored_event(std::chrono::seconds(10));
    if (!error.empty()) {
        fmt::print(stderr, "{}\n", error);
        return kafka_did_not_answer;
    }
    fmt::print("number={}\n", number);
    return 0;
}

} // un-named namespace
} // namespaces

int main(int argc, char** argv) {
    try {
        const std::map<std::string, std::function<int(const kafka_client_test::TestSettings&)>> modes{
            {"publish", kafka_client_test::publish}, {"check", kafka_client_test::check}, {"last", kafka_client_test::last}};
        kafka_client_test::TestSettings settings;
        settings.mode = argc > 1 ? argv[1] : "";
        if (modes.count(settings.mode) == 0) {
            throw std::runtime_error("usage: kafka_client_test publish|check|last [--name=value ...]");
        }
        for (int index = 2; index < argc; ++index) {
            kafka_client_test::apply_setting(settings, argv[index]);
        }
        return modes.at(settings.mode)(settings);
    } catch (const std::exception& error) {
        fmt::print(stderr, "{}\n", error.what());
        return 2;
    }
}
