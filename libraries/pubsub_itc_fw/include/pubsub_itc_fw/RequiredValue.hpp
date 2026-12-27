#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <optional>
#include <string>
#include <utility>

#include <pubsub_itc_fw/PreconditionAssertion.hpp>

namespace pubsub_itc_fw {

/** @ingroup utilities_subsystem */

/**
 * @brief The value held by @p optional, which the calling code requires to be there.
 *
 * Many classes hold an object in a std::optional because it is built after the class is constructed, or only in some
 * configurations, such as the objects that exist only with high availability on. The code that uses such an object is
 * reached only once it has been built, but that is arranged elsewhere: in another function, or in another class that
 * calls this one only when the object exists. Neither the compiler nor clang-tidy can see that arrangement, so the
 * use is checked here instead.
 *
 * An empty optional at this point means that our own code has called a function at a time when it must not, never that
 * the program was given bad input or that the operating system failed. So it is reported with PreconditionAssertion,
 * whose message carries the stack as it stood here: the frame above this one is the caller that found the value
 * missing.
 *
 * The check is one comparison, taken the same way every time, so it costs nothing that can be measured.
 *
 * @param[in] optional The optional the calling code requires to hold a value.
 * @param[in] what     What the value is, and which class requires it, for the message. For example,
 *                     "SequencerThread: the replicated WAL".
 * @return A reference to the value held.
 */
template <typename Value> [[nodiscard]] Value& required_value(std::optional<Value>& optional, const char* what) {
    if (!optional.has_value()) {
        throw PreconditionAssertion(std::string(what) + " is required here and is not there", __FILE__, __LINE__);
    }
    return *optional;
}

/// The same as the version above, for an optional that may not be changed.
template <typename Value> [[nodiscard]] const Value& required_value(const std::optional<Value>& optional, const char* what) {
    if (!optional.has_value()) {
        throw PreconditionAssertion(std::string(what) + " is required here and is not there", __FILE__, __LINE__);
    }
    return *optional;
}

/**
 * @brief The value held by @p optional, an optional returned by a function, which the calling code requires to be there.
 *
 * The value is moved out and returned, not referred to, because the optional is a temporary that ends with the
 * statement: a reference to its value would refer to nothing once the statement had finished.
 *
 * @param[in] optional The optional the calling code requires to hold a value.
 * @param[in] what     What the value is, and which class requires it, for the message.
 * @return The value held.
 */
template <typename Value> [[nodiscard]] Value required_value(std::optional<Value>&& optional, const char* what) {
    if (!optional.has_value()) {
        throw PreconditionAssertion(std::string(what) + " is required here and is not there", __FILE__, __LINE__);
    }
    return std::move(*optional);
}

} // namespaces
