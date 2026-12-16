#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include <pubsub_itc_fw/QuillLogger.hpp>

#include <external_messaging/RegisteredSchema.hpp>
#include <external_messaging/SchemaRegistryAnswer.hpp>

namespace external_messaging {

/**
 * @brief Checks, as a program starts, that the number configured for a schema is the number of the schema the program was built with
 *        (docs/pubsub/oar_external_stream.md, section 8.2).
 *
 * Only a registry that holds a different schema under the number is a reason not to start, because every event would then be misread. A
 * registry that cannot be reached, or that has lost its data, is logged and does not stop the program.
 */
class RegisteredSchemaCheck {
  public:
    /// Asks the registry for the schema with a number, and waits no longer than a limit for the answer.
    using FetchSchema = std::function<SchemaRegistryAnswer(int32_t registry_id, std::chrono::milliseconds time_limit)>;

    /// How long to wait before asking again.
    static constexpr auto retry_interval = std::chrono::milliseconds{200};

    /**
     * @param[in] logger       Where to log the result. It must outlive this object.
     * @param[in] fetch_schema How to ask the registry.
     * @param[in] time_limit   How long to go on asking for, counted from now and shared by every schema checked.
     */
    RegisteredSchemaCheck(pubsub_itc_fw::QuillLogger& logger, FetchSchema fetch_schema, std::chrono::milliseconds time_limit);

    /**
     * @brief Checks one schema. It asks again while the registry gives no answer, or says it has no such schema, until the limit of time
     *        has passed: a registry that is starting gives that answer for schemas it does hold.
     *
     * @param[in] registered   The schema's name, version and configured number.
     * @param[in] avro_schema  The text of the schema the program was built with.
     * @return Why the program must not start, or nothing if it may.
     */
    [[nodiscard]] std::string check(const RegisteredSchema& registered, std::string_view avro_schema) const;

    /**
     * @param[in] first  A schema, as JSON text.
     * @param[in] second Another.
     * @return Whether they are the same text apart from the white space between JSON's words and symbols.
     */
    [[nodiscard]] static bool is_same_schema(std::string_view first, std::string_view second);

  private:
    pubsub_itc_fw::QuillLogger& logger_;
    FetchSchema fetch_schema_;
    std::chrono::steady_clock::time_point deadline_;
};

} // namespaces
