#pragma once

// Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
// SPDX-License-Identifier: Apache-2.0

#include <cstdint>
#include <string>

namespace external_messaging {

/// What came of asking the schema registry for the schema with a given number.
struct SchemaRegistryAnswer {
    enum class Kind : uint8_t {
        Schema,       ///< The registry holds a schema under the number.
        NoSuchSchema, ///< The registry answered that it holds none.
        NoAnswer      ///< The registry could not be reached, refused the request, or sent something that is not an answer.
    };

    Kind kind{Kind::NoAnswer};
    /// The schema, for Kind::Schema. Otherwise what was wrong, for the log.
    std::string text;
};

} // namespaces
