// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include <fmt/format.h>

#include <external_messaging/ConfigurationSectionReader.hpp>

namespace external_messaging {

ConfigurationSectionReader ConfigurationSectionReader::inner(std::string_view name) const {
    return ConfigurationSectionReader(toml_, full_name(name), problems_);
}

std::string ConfigurationSectionReader::full_name(std::string_view key) const {
    return fmt::format("{}.{}", section_, key);
}

size_t ConfigurationSectionReader::array_size(std::string_view key) const {
    return toml_.array_size(full_name(key));
}

bool ConfigurationSectionReader::read_text(std::string_view key, std::string& value) {
    if (!read(key, value)) {
        return false;
    }
    if (value.empty()) {
        add_problem(key, "must not be empty");
        return false;
    }
    return true;
}

void ConfigurationSectionReader::read_file_name(std::string_view key, std::string& value) {
    if (!read_text(key, value)) {
        return;
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(value, error)) {
        add_problem(key, fmt::format("there is no file '{}'", value));
    } else if (::access(value.c_str(), R_OK) != 0) {
        add_problem(key, fmt::format("the file '{}' cannot be read by this process", value));
    }
}

void ConfigurationSectionReader::read_password(std::string_view key, std::string& password) {
    std::string variable;
    if (!read_text(key, variable)) {
        return;
    }
    const char* value = std::getenv(variable.c_str()); // NOLINT(concurrency-mt-unsafe) -- read while the program is starting
    if (value == nullptr || *value == '\0') {
        add_problem(key, fmt::format("the environment variable '{}' is not set", variable));
        return;
    }
    password = value;
}

void ConfigurationSectionReader::read_positive(std::string_view key, std::chrono::milliseconds& value) {
    if (read(key, value) && value.count() <= 0) {
        add_problem(key, "must be more than zero");
    }
}

bool ConfigurationSectionReader::read_positive(std::string_view key, int64_t& value) {
    if (!read(key, value)) {
        return false;
    }
    if (value <= 0) {
        add_problem(key, fmt::format("must be more than zero, and is {}", value));
        return false;
    }
    return true;
}

bool ConfigurationSectionReader::read_positive(std::string_view key, int32_t& value) {
    if (!read(key, value)) {
        return false;
    }
    if (value <= 0) {
        add_problem(key, fmt::format("must be more than zero, and is {}", value));
        return false;
    }
    return true;
}

void ConfigurationSectionReader::leave_unchecked(std::string_view key) const {
    toml_.declare_present_on_purpose(full_name(key), "not checked, because of another problem");
}

void ConfigurationSectionReader::add_problem(std::string_view key, std::string_view what) {
    problems_.push_back(fmt::format("{}: {}", full_name(key), what));
}

} // namespaces
