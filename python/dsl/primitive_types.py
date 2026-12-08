# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""The DSL's primitive types as more than one generator needs them: how many bytes each takes on the wire, and the C++
type that holds it. The names are those the DSL uses: i8, char, bool, i16, i32, i64 and datetime_ns."""

from __future__ import annotations

from typing import Dict

# The number of bytes each primitive takes on the wire, whatever the language reading it.
WIRE_SIZE_IN_BYTES: Dict[str, int] = {
    "i8":          1,
    "char":        1,
    "bool":        1,
    "i16":         2,
    "i32":         4,
    "i64":         8,
    "datetime_ns": 8,
}

# The C++ type that holds each primitive, in the C++ header and in the Python bindings built on it. A datetime_ns is a
# count of nanoseconds, held as a signed 64-bit integer.
CPP_TYPE: Dict[str, str] = {
    "i8":          "int8_t",
    "char":        "char",
    "i16":         "int16_t",
    "i32":         "int32_t",
    "i64":         "int64_t",
    "bool":        "bool",
    "datetime_ns": "int64_t",
}
