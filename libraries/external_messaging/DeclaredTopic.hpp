#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <string_view>
#include <type_traits>

namespace external_messaging {

/**
 * @brief A topic of the external messaging system, named by a value from the list that the DSL generator makes.
 *
 * It can be made only from an enum, such as the generated order_events::ExternalTopic, whose to_string() gives the declared
 * name. A mistyped topic therefore does not compile (docs/pubsub/oar_external_stream.md, section 3.2).
 */
class DeclaredTopic {
  public:
    /**
     * @param[in] topic A value of a generated ExternalTopic enum.
     */
    template <typename TopicEnum, typename = std::enable_if_t<std::is_enum<TopicEnum>::value>>
    explicit DeclaredTopic(TopicEnum topic) : name_(to_string(topic)) {}

    /// The declared name, which is not the full name of the topic in any one environment.
    [[nodiscard]] std::string_view name() const {
        return name_;
    }

  private:
    std::string_view name_;
};

} // namespaces
