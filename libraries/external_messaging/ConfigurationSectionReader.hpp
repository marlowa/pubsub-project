#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <pubsub_itc_fw/TomlConfiguration.hpp>

namespace external_messaging {

/**
 * @brief Reads the keys of one section of a configuration, collecting every problem instead of stopping at the first
 *        (docs/framework/configuration_files.md, section 4).
 */
class ConfigurationSectionReader {
  public:
    /**
     * @param[in] toml     The configuration.
     * @param[in] section  The section's dotted name.
     * @param[in] problems Where each problem found is added. It must outlive this object.
     */
    ConfigurationSectionReader(const pubsub_itc_fw::TomlConfiguration& toml, std::string section, std::vector<std::string>& problems)
        : toml_(toml), section_(std::move(section)), problems_(problems) {}

    /// A reader of the section with this name inside this one, or "name[0]" for an entry of an array.
    [[nodiscard]] ConfigurationSectionReader inner(std::string_view name) const;

    [[nodiscard]] std::string full_name(std::string_view key) const;
    [[nodiscard]] size_t array_size(std::string_view key) const;

    /**
     * @brief Reads a key of any type that TomlConfiguration reads. If it is missing or of the wrong type that is a problem,
     *        and the value is left as it was.
     *
     * @param[in]  key   The key's name in the section.
     * @param[out] value The value.
     * @return Whether it was read.
     */
    template <typename Value> bool read(std::string_view key, Value& value) {
        const auto [found, error] = toml_.get_required(full_name(key), value);
        if (!found) {
            problems_.push_back(error);
        }
        return found;
    }

    /// Reads a text key, which must not be empty.
    bool read_text(std::string_view key, std::string& value);

    /// Reads the name of a file, which must exist and be one this process can read.
    void read_file_name(std::string_view key, std::string& value);

    /// Reads a key that names an environment variable, and takes the password from that variable, which must be set.
    void read_password(std::string_view key, std::string& password);

    /// Reads a length of time, which must be more than zero.
    void read_positive(std::string_view key, std::chrono::milliseconds& value);

    /// Reads a number, which must be more than zero.
    bool read_positive(std::string_view key, int64_t& value);
    bool read_positive(std::string_view key, int32_t& value);

    /// Says that a key, if present, is not to be reported as unknown, because a problem already found stops it being checked.
    void leave_unchecked(std::string_view key) const;

    /// Adds a problem with a key, whose full name is put in front of @p what.
    void add_problem(std::string_view key, std::string_view what);

  private:
    const pubsub_itc_fw::TomlConfiguration& toml_;
    std::string section_;
    std::vector<std::string>& problems_;
};

} // namespaces
