# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
fix_test_client_rest.py -- what fix_client_smoke_test.py and fix_client_burst_test.py both need to drive the Java FIX
test client (java/fix-test-client) through its REST interface.

The FIX test client accepts a Groovy script on POST /api/script/run, runs it against its FIX session, and reports the
script's state and output on GET /api/script. It records every FIX message it sends and receives, which
GET /api/messages returns and DELETE /api/messages clears. This module holds a REST client for that interface, the
function that runs a script and waits for it to finish, the Groovy that logs the session on and sends a new order,
and the FIX values both
tests check the execution reports against.
"""

from __future__ import annotations

import json
import sys
import time
import typing
import urllib.error
import urllib.parse
import urllib.request

# The OrdStatus values of an execution report, as the FIX test client records them: one character each.
ORDSTATUS_NEW = "0"
ORDSTATUS_CANCELED = "4"
# The only OrdStatus values either test expects. The matching engine in this venue never matches one order against
# another, so an order stays New until it is cancelled: there are no partial fills and no fills.
ALLOWED_ORDSTATUS = {ORDSTATUS_NEW, ORDSTATUS_CANCELED}

# The member the FIX test client logs on as, with the password its test configuration gives that member, over TLS.
FIX_COMP_ID = "APM001"
FIX_PASSWORD = "stubpassword"
FIX_USE_TLS = "true"

# Groovy that logs the FIX test client's session on, unless it is already logged on, and waits up to 10 seconds for the
# venue to answer. A script that starts with it goes on only once the session is logged on; otherwise it prints an
# error line and stops.
GROOVY_LOGON = '''
if (!session.isLoggedOn()) {
    session.logon("''' + FIX_COMP_ID + '''", "''' + FIX_PASSWORD + '''", ''' + FIX_USE_TLS + ''')
    def deadline = System.currentTimeMillis() + 10000
    while (!session.isLoggedOn() && System.currentTimeMillis() < deadline) { sleep(200) }
}
if (!session.isLoggedOn()) { out.println "ERROR: logon did not complete"; return }
out.println "logged on"
'''

# Groovy that defines sendNewOrder, which sends one new order with the ClOrdID it is given: a limit order to buy 100
# AAPL at 100.00, the order both tests send.
GROOVY_SEND_NEW_ORDER = '''
def sendNewOrder = { clOrdId ->
    def nos = fix.newOrderSingle()
    nos.set(new quickfix.field.ClOrdID(clOrdId))
    nos.set(new quickfix.field.Symbol("AAPL"))
    nos.set(new quickfix.field.Side(quickfix.field.Side.BUY))
    nos.set(new quickfix.field.OrderQty(100))
    nos.set(new quickfix.field.Price(100.00))
    nos.set(new quickfix.field.OrdType(quickfix.field.OrdType.LIMIT))
    session.send(nos)
}
'''


def log(text: str) -> None:
    """Prints a line to standard output at once."""
    print(text, flush=True)


def die(text: str) -> typing.NoReturn:
    """Prints an error and exits with status 2, which both tests use to say they could not run."""
    log(f"ERROR: {text}")
    sys.exit(2)


class Client:
    """A REST client for the FIX test client, using only the standard library. Any failure to reach the FIX test client
    ends the test through die()."""

    def __init__(self, base: str, timeout: float) -> None:
        """@p base is the FIX test client's address, such as http://localhost:8081; @p timeout is how long, in
        seconds, each request may take."""
        self.base = base.rstrip("/")
        self.timeout = timeout

    def get_json(self, path: str):
        """Sends GET for @p path and returns its JSON body, read; None when the body is empty."""
        request = urllib.request.Request(self.base + path, method="GET")
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                text = response.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as error:
            die(f"GET {path} -> HTTP {error.code}: {error.read().decode('utf-8', 'replace')}")
        except urllib.error.URLError as error:
            die(f"cannot reach fix-test-client at {self.base}{path}: {error.reason} "
                f"(is the stack running and the fix-test-client up?)")
        return json.loads(text) if text.strip() else None

    def post_form(self, path: str, form: dict) -> tuple[int, str]:
        """Sends @p form, form-encoded, by POST to @p path, and returns the HTTP status and the body."""
        body = urllib.parse.urlencode(form).encode()
        request = urllib.request.Request(self.base + path, data=body, method="POST",
                                         headers={"Content-Type": "application/x-www-form-urlencoded"})
        try:
            with urllib.request.urlopen(request, timeout=self.timeout) as response:
                return response.status, response.read().decode("utf-8", "replace")
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode("utf-8", "replace")
        except urllib.error.URLError as error:
            die(f"cannot reach fix-test-client at {self.base}{path}: {error.reason}")


def run_script(client: Client, label: str, content: str, poll_timeout: float, quiet_prefixes: tuple[str, ...]) -> str:
    """Runs the Groovy script @p content on the FIX test client, waits for it to finish, and returns its output.

    Each line of the output is printed, labelled with @p label, except the lines that start with one of
    @p quiet_prefixes, which the test reads for itself, one for each order sent. The test ends through die() when
    another script is already running, when the script fails, or when it has not finished within @p poll_timeout
    seconds."""
    log(f"  submitting script: {label}")
    code, text = client.post_form("/api/script/run", {"content": content})
    if code == 409:
        die("a script is already running on the fix-test-client -- stop it first")
    if code != 200:
        die(f"/api/script/run -> HTTP {code}: {text}")

    deadline = time.monotonic() + poll_timeout
    while time.monotonic() < deadline:
        state = client.get_json("/api/script")
        name = state.get("state", "")
        if name in ("COMPLETED", "FAILED"):
            output = (state.get("output") or "").strip()
            for line in output.splitlines():
                if not line.startswith(quiet_prefixes):
                    log(f"    [{label}] {line}")
            if name == "FAILED":
                die(f"script '{label}' FAILED: {(state.get('errorMessage') or '').strip() or '(no error message)'}")
            log(f"  script '{label}' completed")
            return output
        time.sleep(0.25)
    die(f"script '{label}' did not finish within {poll_timeout:.0f}s")
