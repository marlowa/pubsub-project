// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include "SessionNumbers.hpp"

#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <fmt/format.h>

namespace drop_copy_gateway {

namespace {

// Splits @p line at single spaces.
std::vector<std::string_view> words_of(std::string_view line) {
    std::vector<std::string_view> words;
    size_t start = 0;
    while (start <= line.size()) {
        const size_t space = line.find(' ', start);
        const size_t end = space == std::string_view::npos ? line.size() : space;
        words.push_back(line.substr(start, end - start));
        if (space == std::string_view::npos) {
            break;
        }
        start = space + 1;
    }
    return words;
}

template <typename Number> bool read_number(std::string_view text, Number& number) {
    if (text.empty()) {
        return false;
    }
    const auto result = std::from_chars(text.data(), text.data() + text.size(), number);
    return result.ec == std::errc{} && result.ptr == text.data() + text.size() && number >= 0;
}

} // namespaces

SessionNumbers::~SessionNumbers() {
    close_file();
}

SessionNumbers::SessionNumbers(SessionNumbers&& other)
    : path_(std::move(other.path_))
    , file_descriptor_(std::exchange(other.file_descriptor_, -1))
    , next_outbound_(other.next_outbound_)
    , expected_inbound_(other.expected_inbound_)
    , position_(other.position_)
    , last_report_record_(other.last_report_record_)
    , record_of_outbound_(std::move(other.record_of_outbound_)) {}

SessionNumbers& SessionNumbers::operator=(SessionNumbers&& other) {
    if (this != &other) {
        close_file();
        path_ = std::move(other.path_);
        file_descriptor_ = std::exchange(other.file_descriptor_, -1);
        next_outbound_ = other.next_outbound_;
        expected_inbound_ = other.expected_inbound_;
        position_ = other.position_;
        last_report_record_ = other.last_report_record_;
        record_of_outbound_ = std::move(other.record_of_outbound_);
    }
    return *this;
}

void SessionNumbers::close_file() {
    if (file_descriptor_ >= 0) {
        ::close(file_descriptor_);
        file_descriptor_ = -1;
    }
}

std::tuple<bool, std::string> SessionNumbers::open(const std::string& path, WhenMissing when_missing) {
    close_file();
    path_ = path;
    next_outbound_ = 1;
    expected_inbound_ = 1;
    position_ = 0;
    last_report_record_ = 0;
    record_of_outbound_.assign(1, 0);

    struct stat status {};
    const bool exists = ::stat(path.c_str(), &status) == 0;
    if (!exists && when_missing == WhenMissing::Refuse) {
        return {false, fmt::format("{} is missing, although the trading day has already started", path)};
    }

    if (exists) {
        std::ifstream file(path);
        if (!file) {
            return {false, fmt::format("cannot read {}", path)};
        }
        std::string line;
        size_t line_number = 0;
        while (std::getline(file, line)) {
            ++line_number;
            if (line.empty() || line[0] == '#') {
                continue;
            }
            const std::vector<std::string_view> words = words_of(line);
            bool understood = false;
            if (words[0] == "O" && words.size() == 3) {
                int32_t outbound = 0;
                int64_t record = 0;
                understood = read_number(words[1], outbound) && read_number(words[2], record) && outbound == next_outbound_;
                if (understood) {
                    record_of_outbound_.push_back(record);
                    next_outbound_ = outbound + 1;
                    if (record > last_report_record_) {
                        last_report_record_ = record;
                    }
                    if (record > position_) {
                        position_ = record;
                    }
                }
            } else if (words[0] == "I" && words.size() == 2) {
                understood = read_number(words[1], expected_inbound_) && expected_inbound_ >= 1;
            } else if (words[0] == "P" && words.size() == 2) {
                int64_t record = 0;
                understood = read_number(words[1], record);
                if (understood && record > position_) {
                    position_ = record;
                }
            } else if (words[0] == "Z" && words.size() == 1) {
                understood = true;
                next_outbound_ = 1;
                expected_inbound_ = 1;
                record_of_outbound_.assign(1, 0);
            }
            if (!understood) {
                return {false, fmt::format("{} is damaged: line {} reads '{}'", path, line_number, line)};
            }
        }
    }

    file_descriptor_ = ::open(path.c_str(), O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0644);
    if (file_descriptor_ < 0) {
        return {false, fmt::format("cannot open {} to write to it: {}", path, std::strerror(errno))};
    }
    return {true, std::string()};
}

bool SessionNumbers::append(const std::string& line) { // NOLINT(readability-make-member-function-const) -- writes to the file, which is not const
    if (file_descriptor_ < 0) {
        return false;
    }
    size_t written = 0;
    while (written < line.size()) {
        const ssize_t result = ::write(file_descriptor_, line.data() + written, line.size() - written);
        if (result < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += static_cast<size_t>(result);
    }
    return true;
}

bool SessionNumbers::note_sent(int64_t record) {
    if (!append(fmt::format("O {} {}\n", next_outbound_, record))) {
        return false;
    }
    record_of_outbound_.push_back(record);
    ++next_outbound_;
    if (record > last_report_record_) {
        last_report_record_ = record;
    }
    if (record > position_) {
        position_ = record;
    }
    return true;
}

bool SessionNumbers::note_expected_inbound(int32_t expected) {
    if (!append(fmt::format("I {}\n", expected))) {
        return false;
    }
    expected_inbound_ = expected;
    return true;
}

bool SessionNumbers::note_position(int64_t record) {
    if (record <= position_) {
        return true;
    }
    if (!append(fmt::format("P {}\n", record))) {
        return false;
    }
    position_ = record;
    return true;
}

bool SessionNumbers::note_reset() {
    if (!append("Z\n")) {
        return false;
    }
    next_outbound_ = 1;
    expected_inbound_ = 1;
    record_of_outbound_.assign(1, 0);
    return true;
}

} // namespaces
