# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
gateway_ports.py -- reads the port a deployed order gateway listens on for its members, for the scripts that connect a
load client or a test member to one: perf_run.py, callgrind_run.py and ha_test.py.

The port is read from the instance's own deployed configuration rather than kept as a constant in the scripts, because
the instances of a gateway listen on different ports, and a constant that no longer matches the deployment makes the
gateway look as if it were down.
"""

from __future__ import annotations

import re
from pathlib import Path
from typing import Callable

_LISTEN_PORT = re.compile(r"\s*listen_port\s*=\s*(\d+)")


def gateway_component(gateway: str, instance: str) -> str:
    """The deployed name of instance @p instance ("a" or "b") of the gateway @p gateway ("fix" or "binary"), such as
    fix_order_gateway_a."""
    return f"{'binary' if gateway == 'binary' else 'fix'}_order_gateway_{instance}"


def gateway_listen_port(prefix: Path, gateway: str, instance: str, fail: Callable[[str], None]) -> int:
    """The port instance @p instance of the gateway @p gateway, deployed under @p prefix, listens on for its members.

    The first listen_port in the configuration file is the one: it is in the [network] section, which comes first.
    If the configuration file is not there or gives no listen_port, calls @p fail with a message saying so; @p fail is
    the calling script's way of stopping, and does not return.
    """
    component = gateway_component(gateway, instance)
    directory = "binary_order_gateway" if gateway == "binary" else "fix_order_gateway"
    config = prefix / "etc" / directory / f"{component}.toml"
    if not config.is_file():
        fail(f"{component} config not found: {config}; is instance '{instance}' deployed in this environment?")
    for line in config.read_text(encoding="utf-8").splitlines():
        match = _LISTEN_PORT.match(line)
        if match:
            return int(match.group(1))
    fail(f"no listen_port in {config}")
    return 0  # not reached: fail does not return
