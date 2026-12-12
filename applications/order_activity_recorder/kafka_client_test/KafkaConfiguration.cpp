// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "KafkaConfiguration.hpp"

#include <map>
#include <memory>
#include <stdexcept>
#include <string>

#include <librdkafka/rdkafkacpp.h>

namespace kafka_client_test {

std::unique_ptr<RdKafka::Conf> make_kafka_configuration(const std::map<std::string, std::string>& properties) {
    std::unique_ptr<RdKafka::Conf> configuration(RdKafka::Conf::create(RdKafka::Conf::CONF_GLOBAL));
    std::string error;
    // librdkafka writes its log to stderr unless told otherwise. Lost connections are expected here, and would fill it.
    if (configuration->set("log_level", "0", error) != RdKafka::Conf::CONF_OK) {
        throw std::runtime_error(error);
    }
    for (const auto& [name, value] : properties) {
        if (configuration->set(name, value, error) != RdKafka::Conf::CONF_OK) {
            throw std::runtime_error(error);
        }
    }
    return configuration;
}

} // namespaces
