// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <chrono>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include <fmt/format.h>

#include <external_messaging/RegisteredSchemaCheck.hpp>

#include <external_messaging/RegisteredSchema.hpp>
#include <external_messaging/SchemaRegistryAnswer.hpp>
#include <pubsub_itc_fw/FwLogLevel.hpp>
#include <pubsub_itc_fw/LoggingMacros.hpp>
#include <pubsub_itc_fw/QuillLogger.hpp>

namespace external_messaging {

namespace {

std::string without_layout(std::string_view json) {
    std::string result;
    result.reserve(json.size());
    bool in_string = false;
    bool escaped = false;
    for (const char character : json) {
        if (!in_string && (character == ' ' || character == '\t' || character == '\r' || character == '\n')) {
            continue;
        }
        result.push_back(character);
        if (escaped) {
            escaped = false;
        } else if (in_string && character == '\\') {
            escaped = true;
        } else if (character == '"') {
            in_string = !in_string;
        }
    }
    return result;
}

} // un-named namespace

RegisteredSchemaCheck::RegisteredSchemaCheck(pubsub_itc_fw::QuillLogger& logger, FetchSchema fetch_schema, std::chrono::milliseconds time_limit)
    : logger_(logger), fetch_schema_(std::move(fetch_schema)), deadline_(std::chrono::steady_clock::now() + time_limit) {}

bool RegisteredSchemaCheck::is_same_schema(std::string_view first, std::string_view second) {
    return without_layout(first) == without_layout(second);
}

std::string RegisteredSchemaCheck::check(const RegisteredSchema& registered, std::string_view avro_schema) const {
    SchemaRegistryAnswer answer;
    for (;;) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline_ - std::chrono::steady_clock::now());
        answer = fetch_schema_(registered.registry_id, std::max(left, std::chrono::milliseconds{1}));
        if (answer.kind == SchemaRegistryAnswer::Kind::Schema || std::chrono::steady_clock::now() + retry_interval >= deadline_) {
            break;
        }
        std::this_thread::sleep_for(retry_interval);
    }

    switch (answer.kind) {
        case SchemaRegistryAnswer::Kind::Schema:
            if (!is_same_schema(answer.text, avro_schema)) {
                return fmt::format("the schema registry's schema number {} is not version {} of {}, which this program was built with. Every event would be "
                                   "misread. Deploy this release again, so that the right number is configured",
                                   registered.registry_id, registered.version, registered.message_type);
            }
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Info, "the schema registry confirms that version {} of {} is its schema number {}",
                       registered.version, registered.message_type, registered.registry_id);
            break;
        case SchemaRegistryAnswer::Kind::NoSuchSchema:
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Error,
                       "the schema registry was asked for version {} of {}, and {}. It has probably lost its data, and has to be restored from the latest "
                       "export: until then, consumers that do not already have the schema cannot read events. Events are published, under the number the "
                       "deployment was given",
                       registered.version, registered.message_type, answer.text);
            break;
        case SchemaRegistryAnswer::Kind::NoAnswer:
            PUBSUB_LOG(logger_, pubsub_itc_fw::FwLogLevel::Warning,
                       "the schema registry could not be asked whether its schema number {} is version {} of {}: {}. Events are published, under the number "
                       "the deployment was given",
                       registered.registry_id, registered.version, registered.message_type, answer.text);
            break;
    }
    return "";
}

} // namespaces
