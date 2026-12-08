# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Where generated code is among the loops a generator writes for nested lists and arrays."""

from __future__ import annotations

from dataclasses import dataclass


@dataclass(frozen=True)
class LoopNesting:
    """How deep generated code is among loops over nested lists or arrays, and how far its lines are indented.

    A list of lists is encoded, decoded or printed by a loop inside a loop. Each loop needs a variable of its own, so
    the name of a loop's variable depends on how deep the loop is, and the body of each loop is indented further than
    the loop. A generator starts at depth 0 with the indent of the code around the outermost loop, and passes inner()
    to the code it writes inside each loop.
    """

    indent: str
    depth: int = 0

    def inner(self, extra_indent: str = "    ") -> LoopNesting:
        """The nesting of the body of a loop opened here: one level deeper, and indented by @p extra_indent more."""
        return LoopNesting(self.indent + extra_indent, self.depth + 1)

    @property
    def loop_variable(self) -> str:
        """The name of the variable of a loop opened at this depth: i at depth 0, then j, k and so on to z, then z_,
        z__ and so on."""
        name = "i"
        for _ in range(self.depth):
            name = chr(ord(name) + 1) if name < "z" else name + "_"
        return name
