#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include <pubsub_itc_fw/ConfigurationException.hpp>

namespace pubsub_itc_fw::tests_common {

/// Loads a component's configuration from the text of a file, and returns the settings the loader says are not used.
using SettingsNotUsedLoader = std::function<std::vector<std::string>(const std::string& text)>;

/// One setting of a configuration file: the section it is in, its name, and its value as it is written in the file.
struct WrittenSetting {
    std::string section;
    std::string name;
    std::string value;
};

/// @brief The configuration @p text with @p setting in it, in place of the value it has there, or added if it has none.
[[nodiscard]] inline std::string with_setting(const std::string& text, const WrittenSetting& setting) {
    const std::string header = "[" + setting.section + "]\n";
    const size_t section_start = text.find(header);
    if (section_start == std::string::npos) {
        return text + "\n" + header + setting.name + " = " + setting.value + "\n";
    }
    const size_t first_line = section_start + header.size();
    const size_t section_end = std::min(text.find("\n[", first_line - 1), text.size());
    size_t line = first_line;
    while (line < section_end) {
        const size_t line_end = std::min(text.find('\n', line), text.size());
        const size_t name_end = text.find_first_of(" =", line);
        if (name_end < line_end && text.substr(line, name_end - line) == setting.name) {
            return text.substr(0, line) + setting.name + " = " + setting.value + text.substr(line_end);
        }
        line = line_end + 1;
    }
    return text.substr(0, first_line) + setting.name + " = " + setting.value + "\n" + text.substr(first_line);
}

/// @brief The configuration @p text with processor pinning switched on, and the settings that needs.
[[nodiscard]] inline std::string with_pinning(const std::string& text) {
    std::string pinned = with_setting(text, {"reactor", "cpu_pinning_enabled", "true"});
    for (const std::string name : {"cpu_registry_shm_path", "cpu_registry_lock_file", "cpu_layout_file", "cpu_layout_component"}) {
        pinned = with_setting(pinned, {"reactor", name, "\"" + name + "\""});
    }
    return pinned;
}

/// The settings that have no effect while processor pinning is off.
inline const std::vector<std::string> settings_only_for_pinning = {"reactor.cpu_registry_shm_path", "reactor.cpu_registry_lock_file", "reactor.cpu_layout_file",
                                                                   "reactor.cpu_layout_component"};

/**
 * @brief Checks that @p names have no effect, and are reported so, when the setting @p switched_off is written as given, and
 *        that they are used in @p text as it stands.
 */
inline void check_not_used_when(const SettingsNotUsedLoader& load, const std::string& text, const WrittenSetting& switched_off,
                                const std::vector<std::string>& names) {
    const std::string switch_name = switched_off.section + "." + switched_off.name;
    const auto reported = [](const std::vector<std::string>& settings, const std::string& name) {
        return std::any_of(settings.begin(), settings.end(), [&name](const std::string& setting) { return setting.rfind(name + ": ", 0) == 0; });
    };
    const std::vector<std::string> not_used_when_on = load(text);
    const std::vector<std::string> not_used_when_off = load(with_setting(text, switched_off));
    for (const std::string& name : names) {
        EXPECT_FALSE(reported(not_used_when_on, name)) << name << " is reported as not used although " << switch_name << " is on";
        EXPECT_TRUE(reported(not_used_when_off, name)) << name << " is not reported as not used with " << switch_name << " = " << switched_off.value;
    }
}

/// @brief Checks that a misspelt setting added to @p text, which already has the setting it was meant to be, is refused by name.
inline void check_misspelt_setting_is_refused(const SettingsNotUsedLoader& load, const std::string& text) {
    std::string refusal;
    try {
        static_cast<void>(load(with_setting(text, {"reactor", "cpu_pining_enabled", "true"})));
    } catch (const ConfigurationException& exception) {
        refusal = exception.what();
    }
    EXPECT_NE(refusal.find("settings that nothing reads"), std::string::npos) << "the refusal was: " << refusal;
    EXPECT_NE(refusal.find("reactor.cpu_pining_enabled"), std::string::npos) << "the refusal was: " << refusal;
}

} // namespaces
