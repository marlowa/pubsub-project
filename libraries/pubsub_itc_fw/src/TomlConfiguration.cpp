// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <pubsub_itc_fw/TomlConfiguration.hpp>

#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include <toml++/toml.hpp> // IWYU pragma: keep

#include <fmt/format.h>
#include <fmt/ranges.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>

namespace pubsub_itc_fw {

// Duration suffix constants

namespace {
constexpr std::string_view suffix_ns = "ns";
constexpr std::string_view suffix_us = "us";
constexpr std::string_view suffix_ms = "ms";
constexpr std::string_view suffix_s = "s";
constexpr std::string_view suffix_m = "m";
constexpr std::string_view suffix_h = "h";
} // namespaces

// Pimpl

struct TomlConfiguration::Impl {
    toml::table table;

    // The full name of every key present that has been looked up, and of every key or section declared present on purpose,
    // with the reason.
    std::set<std::string, std::less<>> keys_read;

    // The file the configuration was loaded from, or empty if it was loaded from a string.
    std::string file_name;
    std::map<std::string, std::string, std::less<>> present_on_purpose;

    void replace_table(toml::table replacement) {
        table = std::move(replacement);
        keys_read.clear();
        present_on_purpose.clear();
    }

    // Whether `name` is `section` itself or a key under it.
    static bool is_within(std::string_view name, std::string_view section) {
        if (section.empty() || name == section) {
            return true;
        }
        return name.size() > section.size() && name.substr(0, section.size()) == section && (name[section.size()] == '.' || name[section.size()] == '[');
    }

    /**
     * Adds the name of each key at or under `node`, which is called `name`, that nothing has read. A table, and an array
     * of tables, is not a key itself: the keys inside it are.
     */
    // Calls itself once for each level of tables and arrays in the configuration file, which the file's author decides.
    void add_unread(const toml::node& node, const std::string& name, std::vector<std::string>& unread) const { // NOLINT(misc-no-recursion)
        for (const auto& declared : present_on_purpose) {
            if (is_within(name, declared.first)) {
                return;
            }
        }
        if (const auto* inner = node.as_table()) {
            for (const auto& [key, value] : *inner) {
                add_unread(value, name.empty() ? std::string(key.str()) : fmt::format("{}.{}", name, key.str()), unread);
            }
            return;
        }
        const auto* array = node.as_array();
        if (array != nullptr && !array->empty() && array->get(0)->is_table()) {
            for (size_t index = 0; index < array->size(); ++index) {
                add_unread(*array->get(index), fmt::format("{}[{}]", name, index), unread);
            }
            return;
        }
        if (keys_read.find(name) == keys_read.end()) {
            unread.push_back(name);
        }
    }

    // Helpers for set() with dotted keys

    /**
     * Splits a dotted key like "gateway.listen_port" into a vector of
     * individual key segments: {"gateway", "listen_port"}.
     */
    static std::vector<std::string> split_key(std::string_view key) {
        std::vector<std::string> parts;
        size_t start = 0;
        while (start < key.size()) {
            const size_t dot = key.find('.', start);
            if (dot == std::string_view::npos) {
                parts.emplace_back(key.substr(start));
                break;
            }
            parts.emplace_back(key.substr(start, dot - start));
            start = dot + 1;
        }
        return parts;
    }

    /**
     * Navigates to the parent table for a dotted key, creating intermediate
     * tables as needed. Returns a pointer to the parent table and the final
     * key segment, or nullptr if a non-table node exists at an intermediate path.
     */
    std::pair<toml::table*, std::string> navigate_to_parent(std::string_view key) {
        auto parts = split_key(key);
        if (parts.empty()) {
            return {nullptr, ""};
        }

        toml::table* current = &table;
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            const auto& part = parts[i];
            auto* node = current->get(part);
            if (node == nullptr) {
                current->insert(part, toml::table{});
                node = current->get(part);
            }
            current = node->as_table();
            if (current == nullptr) {
                return {nullptr, ""};
            }
        }
        return {current, parts.back()};
    }

    // Duration helpers

    /**
     * Formats a duration value as a string with the given suffix.
     * e.g. format_duration(30, "s") -> "30s"
     */
    static std::string format_duration(int64_t count, std::string_view suffix) {
        return fmt::format("{}{}", count, suffix);
    }

    /**
     * Parses a duration string like "30s", "500ms", "1m" into a count and
     * suffix. Returns false if the string is malformed.
     */
    static bool parse_duration_string(std::string_view str, int64_t& count, std::string_view& suffix) {
        // Find where the numeric part ends.
        size_t i = 0;
        if (i < str.size() && str[i] == '-') {
            ++i;
        }
        const size_t num_start = (!str.empty() && str[0] == '-') ? 1 : 0;
        size_t num_end = num_start;
        while (num_end < str.size() && (std::isdigit(static_cast<unsigned char>(str[num_end])) != 0)) {
            ++num_end;
        }

        if (num_end == num_start) {
            return false; // no digits
        }

        const auto num_str = str.substr(0, num_end);
        const auto result = std::from_chars(num_str.data(), num_str.data() + num_str.size(), count);
        if (result.ec != std::errc{}) {
            return false;
        }

        suffix = str.substr(num_end);
        return !suffix.empty();
    }

    /**
     * Converts a duration string to nanoseconds. Returns false with an
     * error message if the string is malformed or the suffix is unknown.
     */
    static bool duration_string_to_ns(std::string_view str, int64_t& ns_out, std::string& error) {
        int64_t count = 0;
        std::string_view suffix;
        if (!parse_duration_string(str, count, suffix)) {
            error = fmt::format("'{}' is not a valid duration string", str);
            return false;
        }

        if (suffix == suffix_ns) {
            ns_out = count;
        } else if (suffix == suffix_us) {
            ns_out = count * 1000LL;
        } else if (suffix == suffix_ms) {
            ns_out = count * 1'000'000LL;
        } else if (suffix == suffix_s) {
            ns_out = count * 1'000'000'000LL;
        } else if (suffix == suffix_m) {
            ns_out = count * 60'000'000'000LL;
        } else if (suffix == suffix_h) {
            ns_out = count * 3'600'000'000'000LL;
        } else {
            error = fmt::format("'{}' has unknown duration suffix '{}' "
                                "(expected ns, us, ms, s, m, or h)",
                                str, suffix);
            return false;
        }
        return true;
    }

    /**
     * Converts nanoseconds to a target duration, checking for lossless
     * conversion. Returns false with an error message if lossy.
     */
    template <typename Duration> static bool ns_to_duration(int64_t ns, std::string_view original_str, Duration& out, std::string& error) {
        const auto target_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Duration{1}).count();

        if (target_ns <= 1) {
            // Target is nanoseconds or finer -- always lossless.
            out = std::chrono::duration_cast<Duration>(std::chrono::nanoseconds{ns});
            return true;
        }

        if (ns % target_ns != 0) {
            error = fmt::format("'{}' cannot be converted to the requested "
                                "duration type without loss of precision",
                                original_str);
            return false;
        }

        out = Duration{ns / target_ns};
        return true;
    }

    // Node lookup

    /**
     * Looks up a node by dotted key path using toml::at_path.
     * Returns nullptr if not found. A key that is found counts as read.
     */
    [[nodiscard]] const toml::node* find_node(std::string_view key) {
        const toml::node* node = toml::at_path(table, key).node();
        if (node != nullptr) {
            keys_read.emplace(key);
        }
        return node;
    }

    /**
     * Looks up a string value at key and returns it in duration_str.
     * Returns {false, error} if the key is missing or not a string.
     */
    std::tuple<bool, std::string> get_duration_string(std::string_view key, std::string& duration_str) {
        const auto* node = find_node(key);
        if (node == nullptr) {
            return {false, fmt::format("required key '{}' not found in configuration", key)};
        }
        const auto* v = node->as_string();
        if (v == nullptr) {
            return {false, fmt::format("key '{}' has wrong type "
                                       "(expected duration string e.g. \"30s\")",
                                       key)};
        }
        duration_str = v->get();
        return {true, ""};
    }
};

// TomlConfiguration

TomlConfiguration::TomlConfiguration() : impl_(new Impl{}) {}

TomlConfiguration::~TomlConfiguration() {
    delete impl_;
}

// Population

std::tuple<bool, std::string> TomlConfiguration::load_file(std::string_view path) {
    try {
        impl_->replace_table(toml::parse_file(path));
        impl_->file_name = path;
        return {true, ""};
    } catch (const toml::parse_error& ex) {
        const auto& src = ex.source();
        const std::string error = fmt::format("{}:{}: {}", src.path ? *src.path : std::string(path), src.begin.line, ex.description());
        return {false, error};
    }
}

std::tuple<bool, std::string> TomlConfiguration::load_string(std::string_view toml_content) {
    try {
        impl_->replace_table(toml::parse(toml_content));
        impl_->file_name.clear();
        return {true, ""};
    } catch (const toml::parse_error& ex) {
        const auto& src = ex.source();
        const std::string error = fmt::format("line {}: {}", src.begin.line, ex.description());
        return {false, error};
    }
}

// set() overloads

void TomlConfiguration::set(std::string_view key, const std::string& value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, value);
    }
}

void TomlConfiguration::set(std::string_view key, bool value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, value);
    }
}

void TomlConfiguration::set(std::string_view key, int32_t value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, static_cast<int64_t>(value));
    }
}

void TomlConfiguration::set(std::string_view key, int64_t value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, value);
    }
}

void TomlConfiguration::set(std::string_view key, double value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, value);
    }
}

void TomlConfiguration::set(std::string_view key, std::chrono::nanoseconds value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, Impl::format_duration(value.count(), suffix_ns));
    }
}

void TomlConfiguration::set(std::string_view key, std::chrono::microseconds value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, Impl::format_duration(value.count(), suffix_us));
    }
}

void TomlConfiguration::set(std::string_view key, std::chrono::milliseconds value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, Impl::format_duration(value.count(), suffix_ms));
    }
}

void TomlConfiguration::set(std::string_view key, std::chrono::seconds value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, Impl::format_duration(value.count(), suffix_s));
    }
}

void TomlConfiguration::set(std::string_view key, std::chrono::minutes value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, Impl::format_duration(value.count(), suffix_m));
    }
}

void TomlConfiguration::set(std::string_view key, std::chrono::hours value) {
    auto [parent, leaf] = impl_->navigate_to_parent(key);
    if (parent != nullptr) {
        parent->insert_or_assign(leaf, Impl::format_duration(value.count(), suffix_h));
    }
}

// array_size

size_t TomlConfiguration::array_size(std::string_view key) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return 0;
    }
    const auto* array = node->as_array();
    if (array == nullptr) {
        return 0;
    }
    return array->size();
}

size_t TomlConfiguration::required_array_size(std::string_view key) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        throw ConfigurationException(fmt::format("required key '{}' not found in configuration: write \"{} = []\" if there are none", key, key));
    }
    const auto* array = node->as_array();
    if (array == nullptr) {
        throw ConfigurationException(fmt::format("key '{}' is not an array", key));
    }
    return array->size();
}

bool TomlConfiguration::has_key(std::string_view key) const {
    return impl_->find_node(key) != nullptr;
}

void TomlConfiguration::declare_present_on_purpose(std::string_view key, std::string_view reason) const {
    if (impl_->find_node(key) != nullptr) {
        impl_->present_on_purpose.insert_or_assign(std::string(key), std::string(reason));
    }
}

std::vector<std::string> TomlConfiguration::present_on_purpose() const {
    std::vector<std::string> declarations;
    declarations.reserve(impl_->present_on_purpose.size());
    for (const auto& [key, reason] : impl_->present_on_purpose) {
        declarations.push_back(fmt::format("{}: {}", key, reason));
    }
    return declarations;
}

std::vector<std::string> TomlConfiguration::unread_keys(std::string_view section) const {
    std::vector<std::string> unread;
    const toml::node* node = section.empty() ? &impl_->table : toml::at_path(impl_->table, section).node();
    if (node != nullptr) {
        impl_->add_unread(*node, std::string(section), unread);
    }
    return unread;
}

void TomlConfiguration::declare_each_present_on_purpose(const std::vector<std::string>& keys, std::string_view reason) const {
    for (const std::string& key : keys) {
        declare_present_on_purpose(key, reason);
    }
}

std::vector<std::string> TomlConfiguration::refuse_unread_keys(std::string_view loader_name) const {
    const std::vector<std::string> unread = unread_keys("");
    if (!unread.empty()) {
        const std::string file = impl_->file_name.empty() ? std::string() : impl_->file_name + ": ";
        throw ConfigurationException(fmt::format("{}: {}settings that nothing reads, which may be misspelt: {}", loader_name, file, fmt::join(unread, ", ")));
    }
    return present_on_purpose();
}

// get_required() helpers

namespace {

std::string not_found_error(std::string_view key) {
    return fmt::format("required key '{}' not found in configuration", key);
}

std::string wrong_type_error(std::string_view key, std::string_view expected_type) {
    return fmt::format("key '{}' has wrong type (expected {})", key, expected_type);
}

} // un-named namespace

// get_required() overloads

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::string& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* v = node->as_string();
    if (v == nullptr) {
        return {false, wrong_type_error(key, "string")};
    }
    value = v->get();
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, bool& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* v = node->as_boolean();
    if (v == nullptr) {
        return {false, wrong_type_error(key, "boolean")};
    }
    value = v->get();
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, int32_t& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* v = node->as_integer();
    if (v == nullptr) {
        return {false, wrong_type_error(key, "integer")};
    }
    const int64_t raw = v->get();
    if (raw < INT32_MIN || raw > INT32_MAX) {
        return {false, fmt::format("key '{}': value {} is out of range for int32_t", key, raw)};
    }
    value = static_cast<int32_t>(raw);
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, int64_t& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* v = node->as_integer();
    if (v == nullptr) {
        return {false, wrong_type_error(key, "integer")};
    }
    value = v->get();
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, double& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* v = node->as_floating_point();
    if (v == nullptr) {
        return {false, wrong_type_error(key, "floating point")};
    }
    value = v->get();
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::vector<double>& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* array = node->as_array();
    if (array == nullptr) {
        return {false, wrong_type_error(key, "array of numbers")};
    }

    // Integer elements are accepted as well as floating-point ones, which the scalar double
    // accessor above deliberately does not do. The values this reads are quantities a person
    // writes out as a list -- histogram bucket bounds in nanoseconds, for instance -- and TOML
    // types 10000 as an integer and 10000.0 as a float. Rejecting the integer spelling would
    // mean every entry in such a list needed a trailing .0, and the one entry that was written
    // without it would fail the whole load for no reason a reader could see.
    std::vector<double> parsed;
    parsed.reserve(array->size());
    for (size_t index = 0; index < array->size(); ++index) {
        const toml::node& element = *array->get(index);
        if (const auto* as_float = element.as_floating_point()) {
            parsed.push_back(as_float->get());
        } else if (const auto* as_integer = element.as_integer()) {
            parsed.push_back(static_cast<double>(as_integer->get()));
        } else {
            return {false, fmt::format("configuration key '{}' element {} is not a number", key, index)};
        }
    }

    value = std::move(parsed);
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::vector<std::string>& value) const {
    const auto* node = impl_->find_node(key);
    if (node == nullptr) {
        return {false, not_found_error(key)};
    }
    const auto* array = node->as_array();
    if (array == nullptr) {
        return {false, wrong_type_error(key, "array of strings")};
    }
    std::vector<std::string> parsed;
    parsed.reserve(array->size());
    for (size_t index = 0; index < array->size(); ++index) {
        const auto* as_string = array->get(index)->as_string();
        if (as_string == nullptr) {
            return {false, fmt::format("configuration key '{}' element {} is not a string", key, index)};
        }
        parsed.push_back(as_string->get());
    }
    value = std::move(parsed);
    return {true, ""};
}

// Duration get_required helper -- shared logic now lives in Impl::get_duration_string

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::chrono::nanoseconds& value) const {
    std::string str;
    auto [ok, error] = impl_->get_duration_string(key, str);
    if (!ok) {
        return {false, error};
    }

    int64_t ns = 0;
    if (!Impl::duration_string_to_ns(str, ns, error)) {
        return {false, fmt::format("key '{}': {}", key, error)};
    }
    value = std::chrono::nanoseconds{ns};
    return {true, ""};
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::chrono::microseconds& value) const {
    std::string str;
    auto [ok, error] = impl_->get_duration_string(key, str);
    if (!ok) {
        return {false, error};
    }

    int64_t ns = 0;
    if (!Impl::duration_string_to_ns(str, ns, error)) {
        return {false, fmt::format("key '{}': {}", key, error)};
    }
    return Impl::ns_to_duration(ns, str, value, error) ? std::make_tuple(true, std::string{}) : std::make_tuple(false, fmt::format("key '{}': {}", key, error));
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::chrono::milliseconds& value) const {
    std::string str;
    auto [ok, error] = impl_->get_duration_string(key, str);
    if (!ok) {
        return {false, error};
    }

    int64_t ns = 0;
    if (!Impl::duration_string_to_ns(str, ns, error)) {
        return {false, fmt::format("key '{}': {}", key, error)};
    }
    return Impl::ns_to_duration(ns, str, value, error) ? std::make_tuple(true, std::string{}) : std::make_tuple(false, fmt::format("key '{}': {}", key, error));
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::chrono::seconds& value) const {
    std::string str;
    auto [ok, error] = impl_->get_duration_string(key, str);
    if (!ok) {
        return {false, error};
    }

    int64_t ns = 0;
    if (!Impl::duration_string_to_ns(str, ns, error)) {
        return {false, fmt::format("key '{}': {}", key, error)};
    }
    return Impl::ns_to_duration(ns, str, value, error) ? std::make_tuple(true, std::string{}) : std::make_tuple(false, fmt::format("key '{}': {}", key, error));
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::chrono::minutes& value) const {
    std::string str;
    auto [ok, error] = impl_->get_duration_string(key, str);
    if (!ok) {
        return {false, error};
    }

    int64_t ns = 0;
    if (!Impl::duration_string_to_ns(str, ns, error)) {
        return {false, fmt::format("key '{}': {}", key, error)};
    }
    return Impl::ns_to_duration(ns, str, value, error) ? std::make_tuple(true, std::string{}) : std::make_tuple(false, fmt::format("key '{}': {}", key, error));
}

std::tuple<bool, std::string> TomlConfiguration::get_required(std::string_view key, std::chrono::hours& value) const {
    std::string str;
    auto [ok, error] = impl_->get_duration_string(key, str);
    if (!ok) {
        return {false, error};
    }

    int64_t ns = 0;
    if (!Impl::duration_string_to_ns(str, ns, error)) {
        return {false, fmt::format("key '{}': {}", key, error)};
    }
    return Impl::ns_to_duration(ns, str, value, error) ? std::make_tuple(true, std::string{}) : std::make_tuple(false, fmt::format("key '{}': {}", key, error));
}

// get_required_except() overloads -- delegate to get_required()

void TomlConfiguration::get_required_except(std::string_view key, std::string& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, bool& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, int32_t& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, int64_t& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, double& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::vector<double>& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::vector<std::string>& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::chrono::nanoseconds& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::chrono::microseconds& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::chrono::milliseconds& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::chrono::seconds& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::chrono::minutes& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

void TomlConfiguration::get_required_except(std::string_view key, std::chrono::hours& value) const {
    auto [ok, error] = get_required(key, value);
    if (!ok) {
        throw ConfigurationException(error);
    }
}

} // namespaces
