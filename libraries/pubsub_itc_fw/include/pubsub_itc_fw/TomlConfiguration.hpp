#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#include <pubsub_itc_fw/ConfigurationException.hpp>

namespace pubsub_itc_fw {

/**
 * @brief A strongly-typed wrapper around a TOML configuration store.
 *
 * TomlConfiguration provides two ways to populate itself:
 *
 *   load_file(path)    -- parses a TOML file from disk
 *   load_string(toml)  -- parses TOML from a string (useful in unit tests)
 *   set(key, value)    -- sets individual values programmatically (useful in unit tests)
 *
 * Values are retrieved via two families of overloaded accessors:
 *
 *   get_required()        -- returns std::tuple<bool, std::string>. The bool is
 *                            true on success. On failure the bool is false and the
 *                            string contains a human-readable error message. The
 *                            out-parameter is not modified on failure.
 *                            All overloads are [[nodiscard]].
 *
 *   get_required_except() -- same semantics but throws ConfigurationException
 *                            on failure instead of returning an error tuple.
 *                            Intended for use inside a try block where a
 *                            succession of fetches is performed without
 *                            cluttering the code with tuple checks.
 *
 * Supported types:
 *   std::string, bool, int32_t, int64_t, double, a list of doubles, a list of strings,
 *   std::chrono::nanoseconds, std::chrono::microseconds,
 *   std::chrono::milliseconds, std::chrono::seconds,
 *   std::chrono::minutes, std::chrono::hours
 *
 * Integer types:
 *   int32_t is appropriate for port numbers (valid range 1-65535), small
 *   counts, and enum-like values. int64_t is appropriate for large values
 *   such as buffer sizes and file sizes. No unsigned integer types are
 *   supported -- use int32_t or int64_t and validate the range in application
 *   code where the semantics are understood.
 *
 * Duration values in TOML files must be expressed as a quoted string with a
 * suffix indicating the unit:
 *
 *   "30s"    -- 30 seconds
 *   "500ms"  -- 500 milliseconds
 *   "1m"     -- 1 minute
 *   "2h"     -- 2 hours
 *   "100us"  -- 100 microseconds
 *   "500ns"  -- 500 nanoseconds
 *
 * Conversions between duration types are permitted when lossless. Converting
 * from a coarser to a finer unit (e.g. seconds to milliseconds) is always
 * lossless. Converting from a finer to a coarser unit (e.g. milliseconds to
 * seconds) is only permitted when the stored value is exactly divisible by
 * the conversion factor -- otherwise get_required() returns false and
 * get_required_except() throws ConfigurationException.
 *
 * Nested keys use dotted path notation matching TOML's own section syntax:
 *
 *   config.get_required("gateway.sender_comp_id", value)
 *
 * corresponds to:
 *
 *   [gateway]
 *   sender_comp_id = "GATEWAY"
 *
 * Array-of-tables (TOML [[section]] syntax):
 *
 *   [[credential]]
 *   comp_id = "GATEWAY_ALPHA"
 *   iterations = 4096
 *
 *   [[credential]]
 *   comp_id = "GATEWAY_BETA"
 *   iterations = 4096
 *
 * Use array_size() to get the number of entries, then iterate using indexed
 * paths with get_required() or get_required_except():
 *
 *   for (size_t i = 0; i < config.array_size("credential"); ++i) {
 *       std::string comp_id;
 *       config.get_required_except(
 *           fmt::format("credential[{}].comp_id", i), comp_id);
 *   }
 *
 * A plain array of numbers is read in one call instead, into a std::vector<double>:
 *
 *   order_round_trip_buckets = [10000, 25000, 50000]
 *
 *   std::vector<double> buckets;
 *   config.get_required_except("metrics.order_round_trip_buckets", buckets);
 *
 * Integer and floating-point elements are both accepted and both yield doubles, so the
 * list above does not have to be written 10000.0, 25000.0. Note that the scalar double
 * accessor is stricter and requires a genuine TOML float.
 *
 * Key lookup is case-sensitive, consistent with the TOML specification.
 *
 * The toml++ library is an implementation detail and is not exposed in this
 * header. Application code never needs to include toml++/toml.hpp directly.
 */
class TomlConfiguration {
  public:
    ~TomlConfiguration();

    TomlConfiguration();

    TomlConfiguration(const TomlConfiguration&) = delete;
    TomlConfiguration& operator=(const TomlConfiguration&) = delete;

    // Population

    /**
     * @brief Parses a TOML file from disk and replaces the current contents.
     *
     * On parse error the configuration is left unchanged and the error
     * string includes the filename and line number of the offending line.
     *
     * @param[in] path Path to the TOML file.
     * @return {true, ""} on success. {false, error_message} on failure.
     */
    [[nodiscard]] std::tuple<bool, std::string> load_file(std::string_view path);

    /**
     * @brief Parses TOML from a string and replaces the current contents.
     *
     * Useful in unit tests where a full file is not required. On parse
     * error the configuration is left unchanged.
     *
     * @param[in] toml_content The TOML-formatted string to parse.
     * @return {true, ""} on success. {false, error_message} on failure.
     */
    [[nodiscard]] std::tuple<bool, std::string> load_string(std::string_view toml_content);

    /**
     * @brief Sets a value at the given dotted key path.
     *
     * Creates intermediate tables as needed. Overwrites any existing
     * value at the given path. Useful in unit tests.
     *
     * Duration values are stored as a string with the appropriate suffix
     * (e.g. std::chrono::seconds{30} is stored as "30s").
     *
     * @param[in] key   Dotted key path (e.g. "gateway.sender_comp_id").
     * @param[in] value The value to set.
     */
    void set(std::string_view key, const std::string& value);
    void set(std::string_view key, bool value);
    void set(std::string_view key, int32_t value);
    void set(std::string_view key, int64_t value);
    void set(std::string_view key, double value);
    void set(std::string_view key, std::chrono::nanoseconds value);
    void set(std::string_view key, std::chrono::microseconds value);
    void set(std::string_view key, std::chrono::milliseconds value);
    void set(std::string_view key, std::chrono::seconds value);
    void set(std::string_view key, std::chrono::minutes value);
    void set(std::string_view key, std::chrono::hours value);

    // Array-of-tables

    /**
     * @brief Returns the number of entries in a TOML array-of-tables.
     *
     * Returns 0 if the key does not exist, is not an array, or the array
     * is empty. Use this to iterate over [[section]] blocks:
     *
     *   for (size_t i = 0; i < config.array_size("credential"); ++i) {
     *       config.get_required_except(
     *           fmt::format("credential[{}].comp_id", i), comp_id);
     *   }
     *
     * @param[in] key Top-level key naming the array (e.g. "credential").
     * @return Number of tables in the array, or 0.
     */
    [[nodiscard]] size_t array_size(std::string_view key) const;

    /**
     * @brief Returns the number of entries in a TOML array that the configuration must hold.
     *
     * Unlike array_size(), a missing key is refused, so a file must say that it has no entries rather than say nothing.
     * An array of tables, written as [[section]] blocks, and an empty array, written as "section = []", are both
     * accepted. A key that does not exist, or is not an array, is refused with a ConfigurationException.
     *
     * @param[in] key Top-level key naming the array (e.g. "session").
     * @return Number of entries in the array, which may be 0.
     */
    [[nodiscard]] size_t required_array_size(std::string_view key) const;

    /**
     * @brief Whether the configuration holds @p key, whatever its type.
     *
     * For an optional key: a loader asks this first, and reads the key with get_required_except only when it is
     * there, so that a key written with the wrong type is still refused rather than taken as absent.
     *
     * @param[in] key Dotted key (e.g. "test_events.report_orders_of").
     */
    [[nodiscard]] bool has_key(std::string_view key) const;

    // Keys that nobody reads (docs/framework/configuration_files.md)

    /**
     * @brief Says that @p key, or every key under it if it is a section, is present although nothing reads it, and why.
     *
     * For a section that does not apply as the rest of the file stands, such as that of a system that was not chosen.
     * Does nothing if the key is absent.
     *
     * @param[in] key    Dotted key or section (e.g. "external_messaging.pulsar").
     * @param[in] reason Why it is not read (e.g. "system is kafka").
     */
    void declare_present_on_purpose(std::string_view key, std::string_view reason) const;

    /// Each declaration made, as "key: reason", for the program to log when it starts.
    [[nodiscard]] std::vector<std::string> present_on_purpose() const;

    /**
     * @brief The full name of every key in @p section that is present, has not been looked up since the configuration was
     *        loaded, and has not been declared present on purpose. Such a key is usually a mistyped name.
     *
     * Any lookup of a key that is present counts, whether or not its value was of the right type. Looking up a section
     * does not count as looking up the keys in it. Called once all reading is complete.
     *
     * @param[in] section Dotted name of the section, or empty for the whole configuration.
     */
    [[nodiscard]] std::vector<std::string> unread_keys(std::string_view section) const;

    /// As declare_present_on_purpose(), for each of several keys or sections that are not read for the same reason.
    void declare_each_present_on_purpose(const std::vector<std::string>& keys, std::string_view reason) const;

    /**
     * @brief Refuses a configuration that holds a key nothing has read and no declaration explains. Each component's loader
     *        calls it last, once every other loader it uses has read what it needs.
     *
     * @param[in] loader_name The loader, for the start of the message, as in its other messages.
     * @return present_on_purpose(), for the component to log when it starts.
     *
     * Throws ConfigurationException naming the file, if there is one, and every such key.
     */
    [[nodiscard]] std::vector<std::string> refuse_unread_keys(std::string_view loader_name) const;

    // Error-returning accessors

    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::string& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, bool& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, int32_t& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, int64_t& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, double& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::vector<double>& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::vector<std::string>& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::chrono::nanoseconds& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::chrono::microseconds& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::chrono::milliseconds& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::chrono::seconds& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::chrono::minutes& value) const;
    [[nodiscard]] std::tuple<bool, std::string> get_required(std::string_view key, std::chrono::hours& value) const;

    // Exception-throwing accessors

    void get_required_except(std::string_view key, std::string& value) const;
    void get_required_except(std::string_view key, bool& value) const;
    void get_required_except(std::string_view key, int32_t& value) const;
    void get_required_except(std::string_view key, int64_t& value) const;
    void get_required_except(std::string_view key, double& value) const;
    void get_required_except(std::string_view key, std::vector<double>& value) const;
    void get_required_except(std::string_view key, std::vector<std::string>& value) const;
    void get_required_except(std::string_view key, std::chrono::nanoseconds& value) const;
    void get_required_except(std::string_view key, std::chrono::microseconds& value) const;
    void get_required_except(std::string_view key, std::chrono::milliseconds& value) const;
    void get_required_except(std::string_view key, std::chrono::seconds& value) const;
    void get_required_except(std::string_view key, std::chrono::minutes& value) const;
    void get_required_except(std::string_view key, std::chrono::hours& value) const;

  private:
    // Pimpl idiom: keeps toml++/toml.hpp entirely out of this header.
    // Application code that includes TomlConfiguration.hpp never sees toml++.
    struct Impl;
    Impl* impl_;
};

} // namespaces
