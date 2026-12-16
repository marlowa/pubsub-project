#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>

#include <external_messaging/SchemaRegistryAnswer.hpp>
#include <external_messaging/SchemaRegistryConfiguration.hpp>

namespace external_messaging {

/**
 * @brief Asks a schema registry for schemas, over encrypted connections, with libcurl.
 *
 * It uses the interface Confluent defined for its own registry, which the other registries also serve. The registry's certificate must
 * be signed by the authority the configuration names and must name the host in the configured address, because the password is sent over
 * the connection.
 *
 * It is for use while a program starts, on its main thread and before other threads use libcurl, because each request waits for its
 * answer.
 */
class SchemaRegistryClient {
  public:
    ~SchemaRegistryClient();
    explicit SchemaRegistryClient(SchemaRegistryConfiguration configuration);

    SchemaRegistryClient(const SchemaRegistryClient&) = delete;
    SchemaRegistryClient& operator=(const SchemaRegistryClient&) = delete;
    SchemaRegistryClient(SchemaRegistryClient&&) = delete;
    SchemaRegistryClient& operator=(SchemaRegistryClient&&) = delete;

    /**
     * @param[in] registry_id The number of the schema to ask for.
     * @param[in] time_limit  How long to wait for the answer.
     */
    [[nodiscard]] SchemaRegistryAnswer fetch_schema(int32_t registry_id, std::chrono::milliseconds time_limit) const;

  private:
    SchemaRegistryConfiguration configuration_;
};

} // namespaces
