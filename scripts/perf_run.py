#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
perf_run.py — start the full FIX sequencer system under perf, fire NOS orders
              via fix8, SIGTERM all processes, and produce per-process perf
              reports and flamegraph SVGs.

Usage (from the project root):
    ./perf_run.py                              # 1 client, 1 burst
    ./perf_run.py --burst=5                    # 1 client, 5 x T = 5000 orders
    ./perf_run.py --clients=3                  # 3 concurrent clients, 1 burst each
    ./perf_run.py --burst=4 --clients=2        # 2 clients x 4 bursts = 8000 orders
    ./perf_run.py installed --burst=2    # explicit install prefix

Options:
    --burst=N    Number of times the 'T' command is sent per fix8 session.
                 Each 'T' sends 1000 NOS messages.  Default: 1.
    --clients=N  Number of concurrent fix8 sessions.  All sessions start
                 simultaneously and each sends --burst T commands.  Default: 1.

Output directory:
    <prefix>/perf/<YYYYMMDD_HHMMSS>/
        <name>.perf.data     raw perf samples (one per process)
        <name>.perf.stderr   perf record stderr (for sanity checking)
        <name>.svg           flamegraph SVG (requires FlameGraph scripts)
        <name>.jpg           flamegraph JPG (requires ImageMagick convert)
        report.txt           combined perf report (--stdio, flat)
        round_trip.png       the order round trip's p50, p90, p99 and p99.9 through the load, with
                             orders a second underneath, drawn by pubsub_metrics.py from Prometheus
                             (needs Prometheus running; the run says so when it is not)
"""

from __future__ import annotations

import argparse
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path

import deployment_freshness
import gateway_ports
import devenv
import measurement_machine
import operator_requests
import venue_events
from gateway_ports import gateway_component
from scram_credentials import write_scram_credential
from toml_parser import read_toml

# ── fix8 authentication ───────────────────────────────────────────────────────
# fix8's f8test never sends tag 554 (Password), so it authenticates with an
# empty password.  FIX8_COMP_ID is the SenderCompID in myfix_gateway_client.xml.
# ensure_fix8_credentials() rewrites the credential in credentials.toml before
# the auth service starts, bypassing whatever the database holds.
FIX8_COMP_ID = "CLIENT"
FIX8_PASSWORD = ""       # empty: f8test sends no Password tag

# ── the Python FIX client ─────────────────────────────────────────────────────
# --fix-client python sends the FIX load with python/tools/fix_file_client instead of f8test. Each client is one process
# that logs on, sends the orders in FIX_LOAD_ORDERS, waits for every one to be answered, logs out and exits, with an
# exit status that says whether all of that happened. It sends a password, so its credentials are written for this one.
_PROJECT_ROOT = Path(__file__).resolve().parent.parent
FIX_FILE_CLIENT = _PROJECT_ROOT / "python" / "tools" / "fix_file_client" / "fix_file_client.py"
FIX_LOAD_ORDERS = _PROJECT_ROOT / "python" / "tools" / "fix_file_client" / "examples" / "new_orders_with_groups.fix"
FIX_LOAD_PASSWORD = "fixloadpassword"
# How long a Python client may take, once every order has been answered, to log out and exit.
FIX_CLIENT_EXIT_TIMEOUT = 60.0
# How long a Python client waits for its socket to take one message before it gives up. A gateway that cannot keep up
# stops reading, and the socket then takes nothing until it catches up: that is the backpressure a saturation run
# exists to produce, so the client must wait through it, as f8test does, rather than fail after its default 5 seconds.
FIX_CLIENT_SEND_TIMEOUT = 120.0
# The figures each Python client's summary ends with: its offered and answered rates, and how much its sends waited.
_FIX_CLIENT_FIGURES = re.compile(r"offeredPerSecond=(\d+) answeredPerSecond=(\d+) socketSendSeconds=([\d.]+) sendsThatWaited=(\d+)")

# ── tunables ──────────────────────────────────────────────────────────────────
STARTUP_DELAY   = 1.0    # seconds between app launches
# Longest the venue may take, from the last component started, to have a leader for each pair and the gateway under
# test connected to a sequencer, as the components' test events say. A limit, not a wait: it ends when they say so.
READY_TIMEOUT   = 60.0
# The trading day every sequencer is started for: today's date, fixed when the run starts.
TRADING_DAY = int(time.strftime("%Y%m%d"))
# Longest we will wait for every FIX session to be established before giving up. A limit
# rather than a fixed sleep: the wait ends as soon as the gateway reports the last session,
# so a fast machine is not delayed, and a slow one is not sent orders it cannot deliver.
FIX8_LOGON_TIMEOUT = 30.0
ORDER_TIMEOUT   = 180.0  # seconds to wait for ord1000 in the ME log
POST_ORDER_WAIT = 15.0   # seconds after last order before SIGTERM, for the pipeline to
                         # drain.  It used to also have to cover the cancel-on-disconnect
                         # burst, which fired the moment the load client's socket closed;
                         # with a grace period configured that no longer happens inside a
                         # run, so the ER counts now reflect order flow alone.
CALLGRAPH        = "dwarf" # dwarf unwinds across the user/kernel boundary; resolves the
                           # otherwise-anonymous kernel stacks that dominate the gateway profile.
                           # fp would suffice for pure-userspace profiling but loses the call
                           # chain whenever a sample lands inside a syscall (epoll, recv, send).
DWARF_STACK_SIZE = 4096    # bytes per sample; default 8192 — halving saves significant RAM
PERF_MMAP_SIZE   = "16M"   # per-CPU ring-buffer cap passed to -m; prevents OOM under load
FREQ             = 99      # perf sample frequency (Hz)
# Only the gateway instance under test and the matching engine are profiled.  Profiling
# arbiters, the witness, and both sequencers with DWARF is expensive and rarely useful;
# the hot path is gateway and ME.  The set is built in main() from --gateway and
# --gateway-instance, because which gateway is the target is a per-run choice.

# The binary gateway's client listener host, and the burst size both load tools use.
# 1000 is fix8's "T" command, so --burst means the same thing for either gateway.  The
# port is not a constant: it is read from the chosen instance's deployed configuration,
# because the instances listen on different ports and a constant would drift.
BINARY_GATEWAY_HOST = "127.0.0.1"
ORDERS_PER_BURST    = 1000


def client_command(command: list[str], client_cpus: str) -> list[str]:
    """@p command, run under taskset on the CPUs @p client_cpus (--client-cpus), as taskset takes them, when they are
    given, and left to the scheduler when @p client_cpus is empty. A client left to the scheduler lands on the venue's
    own cores now and then, which makes the 99th percentile vary from run to run by more than a change to the venue
    does."""
    return ["taskset", "-c", client_cpus] + command if client_cpus else command

# The binary gateway authenticates with SCRAM, so the load client needs credentials.
# These are provisioned into credentials.toml at the start of each run.
BINARY_LOAD_COMP_ID_PREFIX = "LOADCLIENT"
BINARY_LOAD_PASSWORD       = "loadclientpassword"
SHUTDOWN_TIMEOUT = 5.0   # seconds to wait for each app to exit after SIGTERM
MAX_ORDER_TIMEOUT = 120.0  # hard cap on order/ER completion wait (2 minutes)
# How long the ME's accepted-order counter may stand still before it is called a
# stall. Long enough not to fire on a rehash pause -- one measured over a second.
ORDER_STALL_SECONDS = 10.0

# The gateway's counters (applications/fix_common/GatewayProgressMetrics.hpp): what it took from members and what it
# answered, read from its metrics endpoint while it runs, since a stopped gateway has none. They are how this script
# knows a run has finished. Every new order is answered by a report delivered, a report dropped because its member's
# session had gone, or a refusal, so a run of new orders has finished when those three together reach the orders sent.
GATEWAY_COUNTERS = {
    "received": "gateway_orders_received_total",
    "sent": "gateway_execution_reports_sent_total",
    "dropped": "gateway_execution_reports_dropped_total",
    "refused": "gateway_orders_refused_total",
    "established": "gateway_sessions_established_total",
    "lost": "gateway_sessions_lost_total",
    "gap_fills": "gateway_gap_fills_sent_total",
}

FIX8_DIR  = Path("/home/marlowa/mystuff/fix8_install")
FIX8_BIN  = FIX8_DIR / "bin" / "f8test"
FIX8_CFG  = "myfix_gateway_client.xml"
FLAMEGRAPH = Path("/home/marlowa/mystuff/FlameGraph")
# ──────────────────────────────────────────────────────────────────────────────


def log(msg: str) -> None:
    """Print a timestamped progress line, flushed so a piped run stays readable."""
    print(f"[{datetime.now().strftime('%H:%M:%S')}] {msg}", flush=True)


def die(msg: str) -> None:
    """Report a fatal problem and stop. Nothing here is recoverable enough to continue."""
    log(f"ERROR: {msg}")
    sys.exit(1)


# ── Gateway instances ─────────────────────────────────────────────────────────
# Each gateway protocol runs as several instances (fix_order_gateway_a,
# fix_order_gateway_b, and the same pair for binary) so that losing one does not take
# every session with it. They listen on different ports, so driving a chosen instance
# means pointing the load generator at that port.
#
# The port is always read from the instance's own deployed TOML rather than kept as a
# constant here, because a constant drifts from the deployment silently and the failure
# looks like the gateway being down.
#
# For FIX there is a second reason: f8test takes its target from an XML session config
# that lives in the fix8 installation, outside this repo. Rather than requiring a
# hand-maintained file per instance, the port read here is written into a generated copy
# of that config.

def gateway_listen_port(prefix: Path, gateway: str, instance: str) -> int:
    """The port instance @p instance of the gateway @p gateway listens on for its members, read from its deployed
    configuration; stops the run if it cannot be read."""
    return gateway_ports.gateway_listen_port(prefix, gateway, instance, die)


def fix_load_password(fix_client: str) -> str:
    """The password the FIX load client @p fix_client logs on with: none for f8test, which sends no Password tag, and
    FIX_LOAD_PASSWORD for the Python client."""
    return FIX8_PASSWORD if fix_client == "fix8" else FIX_LOAD_PASSWORD


def fix8_comp_ids(clients: int) -> list[str]:
    """The comp id each f8test client logs on with -- one per client, never shared.

    Mirrors binary_load_comp_ids deliberately: a single session keeps the bare name, and
    more than one appends an index.

    Concurrent clients MUST NOT share a comp id. A comp id plus its protocol is the session
    identity the matching engine keys its book by and the sequencer routes reports by, so N
    clients sharing one are one session as far as the venue is concerned -- and since
    f8test numbers its ClOrdIDs ord1, ord2, ... from one in every process, all but the first
    client's orders would be rejected as duplicates. The venue rule is the same: one comp id
    holds a session once.
    """
    if clients == 1:
        return [FIX8_COMP_ID]
    return [f"{FIX8_COMP_ID}-{index + 1}" for index in range(clients)]


def fix8_config_for_client(prefix: Path, instance: str, comp_id: str) -> str:
    """Return the name of an f8test config aimed at one gateway instance as one comp id.

    The stock config is used unchanged only for the common case -- instance 'a' with a
    single client under the default comp id -- so that the simplest run behaves exactly as
    it always has. Anything else gets a generated copy with the port and the sender comp id
    rewritten, written beside the original because f8test resolves the name relative to its
    own directory.
    """
    if instance == "a" and comp_id == FIX8_COMP_ID:
        return FIX8_CFG

    port = gateway_listen_port(prefix, "fix", instance)
    source = FIX8_DIR / FIX8_CFG
    if not source.is_file():
        die(f"fix8 session config not found: {source}")

    text, port_count = re.subn(r'port="\d+"', f'port="{port}"', source.read_text(), count=1)
    if port_count == 0:
        die(f"no port attribute to rewrite in {source}")
    text, comp_count = re.subn(r'sender_comp_id="[^"]*"', f'sender_comp_id="{comp_id}"', text, count=1)
    if comp_count == 0:
        die(f"no sender_comp_id attribute to rewrite in {source}")

    generated_name = f"myfix_gateway_client_{instance}_{comp_id}.xml"
    (FIX8_DIR / generated_name).write_text(text)
    return generated_name


def ensure_fix8_credentials(creds_file: Path, comp_ids: list[str], password: str,
                            logon_mode: str) -> None:
    """Provision a credential for every comp id the f8test clients authenticate with.

    One per client, because each client now has its own identity -- see fix8_comp_ids.

    Skipped when logon_mode == 'proprietary' (no SCRAM involved).
    """
    if logon_mode == "proprietary":
        log(f"  proprietary logon mode -- skipping SCRAM credential rewrite for {len(comp_ids)} comp id(s)")
        return
    for comp_id in comp_ids:
        write_scram_credential(creds_file, comp_id, password)
        log(f"  SCRAM credential for '{comp_id}' (password={password!r}) written to {creds_file.name}")


def ensure_binary_load_credentials(creds_file: Path, clients: int) -> None:
    """Provision a credential for each comp id binary_load_client will log on with.

    The binary gateway authenticates every session, and the load client gives each of its
    sessions a distinct comp id because the gateway refuses a duplicate. So a run needs one
    credential per session, not the single one f8test needs, and the names have to match
    exactly what the client derives from its prefix.
    """
    for comp_id in binary_load_comp_ids(clients):
        write_scram_credential(creds_file, comp_id, BINARY_LOAD_PASSWORD)
    log(f"  {clients} SCRAM credential(s) written for the binary load client")


def binary_load_comp_ids(clients: int) -> list[str]:
    """The comp ids binary_load_client uses -- must mirror its own naming exactly.

    A single session keeps the bare prefix; more than one appends an index. Getting this
    wrong provisions credentials nobody asks for and refuses the logons that do arrive.
    """
    if clients == 1:
        return [BINARY_LOAD_COMP_ID_PREFIX]
    return [f"{BINARY_LOAD_COMP_ID_PREFIX}-{index + 1}" for index in range(clients)]


def set_fix_capture_enabled(config_path: Path, enabled: bool) -> None:
    """Sets the enabled setting of the gateway configuration's [fix_capture] section, and no other section's: the file has
    others, such as [metrics] and [fix_tls], each with an enabled setting of its own."""
    text = config_path.read_text(encoding="utf-8")
    section = re.search(r'(?ms)^\[fix_capture\]\n(.*?)(?=^\[|\Z)', text)
    if section is None:
        die(f"{config_path} has no [fix_capture] section")
    body = re.sub(r'(?m)^(enabled\s*=\s*)(true|false)', lambda m: m.group(1) + ("true" if enabled else "false"), section.group(1), count=1)
    config_path.write_text(text[:section.start(1)] + body + text[section.end(1):], encoding="utf-8")


def resolve_prefix(raw: str) -> Path:
    """Turn the install prefix argument into an absolute directory, or stop.

    A relative prefix is taken relative to the project root, not to the current directory, so that "installed" means the
    project's install directory wherever the script is run from. Resolved rather than used as given, because everything
    downstream builds paths from it and a relative one would resolve against whatever directory a component was started
    in.
    """
    p = Path(raw)
    if not p.is_absolute():
        p = Path(__file__).resolve().parent.parent / p
    p = p.resolve()
    if not p.is_dir():
        die(f"install prefix '{raw}' does not exist or is not a directory")
    return p


def add_load_arguments(parser: argparse.ArgumentParser) -> None:
    """Adds to @p parser the arguments that perf_run.py and callgrind_run.py share: the install prefix, the number of
    bursts and clients, FIX capture, and which gateway the load is sent to."""
    parser.add_argument("prefix", nargs="?", default="installed",
                        metavar="install_prefix",
                        help="Path to the cmake install prefix (default: installed)")
    parser.add_argument("--burst", type=int, default=1, metavar="N",
                        help="Number of T commands per fix8 session (each T = 1000 NOS). Default: 1")
    parser.add_argument("--clients", type=int, default=1, metavar="N",
                        help="Number of concurrent fix8 sessions. Default: 1")
    parser.add_argument("--capture", action="store_true", default=False,
                        help="Enable FIX capture (writes all wire bytes to fix_capture.bin).")
    parser.add_argument("--fix-client", choices=["fix8", "python"], default="fix8",
                        help="Which program sends the FIX load. 'fix8' (default): f8test, one process per session, each "
                             "T command 1,000 orders. 'python': python/tools/fix_file_client, one process per session, "
                             "sending the orders in its examples/new_orders_with_groups.fix, which have the same fields "
                             "and groups as f8test's.")
    parser.add_argument("--gateway", choices=["fix", "binary"], default="fix",
                        help="Which gateway to load and profile.  'fix' (default): the ASCII "
                             "FIX gateway, driven by fix8's f8test.  'binary': the binary "
                             "gateway, driven by binary_load_client.  Both send the same "
                             "orders into the same book, so the two runs are comparable.")


def check_load_arguments(parser: argparse.ArgumentParser, args: argparse.Namespace) -> None:
    """Stops the script, through @p parser, if the arguments add_load_arguments added, with --rate, contradict each
    other or are out of range."""
    if args.burst < 1:
        parser.error("--burst must be >= 1")
    if args.clients < 1:
        parser.error("--clients must be >= 1")
    if args.rate and args.gateway != "binary":
        parser.error("--rate applies only to --gateway binary; neither FIX load client, f8test or the Python client, has rate control")
    if args.capture and args.gateway != "fix":
        parser.error("--capture is FIX wire capture and applies only to --gateway fix")
    if args.fix_client == "python" and getattr(args, "logon_mode", "scram") != "scram":
        parser.error("--fix-client python logs on with a password, so it needs --logon-mode scram")


def use_installed_libraries(prefix: Path) -> None:
    """Puts the install's lib directory at the front of LD_LIBRARY_PATH, so that every component this script starts finds
    the installed shared libraries."""
    lib_dir = str(prefix / "lib")
    existing = os.environ.get("LD_LIBRARY_PATH", "")
    os.environ["LD_LIBRARY_PATH"] = f"{lib_dir}:{existing}" if existing else lib_dir


def export_credentials(etc_dir: Path) -> Path:
    """Exports the members' credentials and the firms' shares from the database into the install's configuration, with
    db/export_credentials.py, and returns the credentials file; stops the run if the export fails."""
    log("Exporting credentials ...")
    creds_file = etc_dir / "authentication_service" / "credentials.toml"
    result = subprocess.run(
        # Host and port are left to export_credentials.py, which resolves them from
        # PGHOST/PGPORT. Naming them here hardcoded 5432 for every run of this script.
        [sys.executable, str(Path(__file__).resolve().parent.parent / "db" / "export_credentials.py"),
         "--credentials-file", str(creds_file),
         "--firm-shares-file", str(etc_dir / "sequencer" / "firm_shares.toml"),
         "--db-name", "pubsub",
         "--db-user", "pubsub_app"],
        capture_output=True, text=True, check=False,
    )
    if result.returncode != 0:
        die(f"export_credentials.py failed:\n{result.stderr.strip()}")
    log("  credentials exported")
    return creds_file


def start_trading_once_ready(prefix: Path, app_procs: list[tuple[str, subprocess.Popen]], listener,
                             gateway_under_test: str, timeout: float) -> venue_events.Leaders:
    """Checks that every component in @p app_procs is still running, waits up to @p timeout seconds until the venue is
    ready, as the components' test events say, and starts the trading day; returns which instance of each pair leads.
    Stops the run if a component has died, the venue does not become ready, or the trading day does not start."""
    for name, proc in app_procs:
        if proc.poll() is not None:
            die(f"{name} (PID {proc.pid}) died during startup "
                f"(exit code {proc.returncode})")

    log(f"Waiting until the venue is ready (up to {timeout:.0f}s) ...")
    try:
        leaders = venue_events.wait_until_ready(listener, gateway_under_test, timeout, log)
    except TimeoutError as error:
        die(f"the venue did not become ready: {error}")
    # Every member's command is refused until the WAL holds a start of day; the sequencer follows pre-open at once with
    # open (docs/venue/trading_day_plan.md).
    log(f"Starting trading day {TRADING_DAY} ...")
    if not operator_requests.start_trading_day(prefix, TRADING_DAY, Path(sys.argv[0]).stem, timeout=timeout, say=log):
        die(f"trading day {TRADING_DAY} did not start, so every order would be refused")
    return leaders


def count_status(actual: int, expected: int) -> str:
    """OK when @p actual is @p expected, and otherwise by how much it is over or short."""
    diff = actual - expected
    if diff == 0:
        return "OK"
    if diff > 0:
        return f"EXCESS by +{diff:,}"
    return f"SHORT by {-diff:,}"


def log_gateway_answers(gateway_counts: dict[str, int], total_orders: int) -> None:
    """Logs, from the gateway's counters @p gateway_counts, how many of the @p total_orders orders it received, how many
    execution reports it sent and dropped, whether that is one report for each order, and how many gap fills it sent."""
    gw_er_sent = gateway_counts["sent"]
    gw_er_dropped = gateway_counts["dropped"]
    gw_nos_recv = gateway_counts["received"]
    log(f"  GW-NOS-RECV   : {gw_nos_recv:>10,} / {total_orders:,}  {count_status(gw_nos_recv, total_orders)}")
    log(f"  GW-ER-SENT    : {gw_er_sent:>10,} / {total_orders:,}  {count_status(gw_er_sent, total_orders)}")
    if gw_er_dropped > 0:
        log(f"  GW-ER-DROPPED : {gw_er_dropped:>10,}            (client disconnected before delivery)")
    # A report is accounted for whether delivered or dropped; compare that total with the orders received.
    er_discrepancy = gw_er_sent + gw_er_dropped - gw_nos_recv
    if er_discrepancy == 0:
        log("  NOS→ER match  : YES — one ER (sent or dropped) per NOS")
    elif er_discrepancy > 0:
        log(f"  NOS→ER match  : {er_discrepancy:,} extra ERs (partial fills or late cancel ACKs)")
    else:
        log(f"  NOS→ER match  : NO — {-er_discrepancy:,} ERs unaccounted for vs NOS")
    if gateway_counts["gap_fills"] > 0:
        log(f"  Gap fills     : {gateway_counts['gap_fills']:>10,}  (FIX SequenceReset-GapFill sent in response to ResendRequest)")


def preflight(prefix: Path, profiler: str = "perf", fix_client: str = "fix8") -> None:
    """Checks that the FIX load client @p fix_client, the profiler @p profiler and every binary a run starts are there,
    and stops the run, saying which is missing, if one is not.

    Run before the venue rather than after, so a missing profiler or an unbuilt component is
    reported in seconds instead of after a venue has been brought up and torn down.
    """
    if fix_client == "fix8" and (not FIX8_BIN.is_file() or not os.access(FIX8_BIN, os.X_OK)):
        die(f"f8test not found or not executable: {FIX8_BIN}")
    if fix_client == "python":
        for path in (FIX_FILE_CLIENT, FIX_LOAD_ORDERS):
            if not path.is_file():
                die(f"the Python FIX client needs {path}, which is not there")
    if subprocess.call(["which", profiler],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) != 0:
        die(f"'{profiler}' not found in PATH")
    for name in ("witness", "arbiter", "sequencer", "matching_engine", "fix_order_gateway"):
        exe = prefix / "bin" / name
        if not exe.is_file() or not os.access(exe, os.X_OK):
            die(f"binary not found or not executable: {exe}")


def launch_app(name: str, bin_name: str, config: Path,
               bin_dir: Path, log_dir: Path,
               *, workdir: Path | None = None) -> subprocess.Popen:
    """Start one component with its stdout and stderr captured to the log directory.

    The working directory matters: a component resolves its certificates and data files
    relative to its own etc/ directory, so it is started there rather than here.
    """
    if not config.is_file():
        die(f"config not found: {config}")
    log_file = log_dir / f"{name}.log"
    log(f"Starting {name} ...")
    cwd = str(workdir) if workdir is not None else str(log_dir)
    with open(log_dir / f"{name}.stdout", "w", encoding="utf-8") as stdout_fh:
        # Not in a with block: it outlives this function. The component, which runs for the whole run and is stopped at its end.
        # pylint: disable-next=consider-using-with
        proc = subprocess.Popen(
            [str(bin_dir / bin_name), str(log_file), str(config)] + ["--trading-day", str(TRADING_DAY)],
            cwd=cwd,
            stdout=stdout_fh,
            stderr=subprocess.STDOUT,
        )
    log(f"  {name} PID {proc.pid}")
    return proc


def attach_perf(name: str, pid: int, perf_dir: Path) -> subprocess.Popen:
    """Attach perf record to a running component, writing its samples to the run directory.

    Only the components under measurement are profiled: perf's own overhead lands on the
    machine being measured, so profiling everything would change what is being observed.
    """
    data_file  = perf_dir / f"{name}.perf.data"
    stderr_file = perf_dir / f"{name}.perf.stderr"
    call_graph_arg = f"{CALLGRAPH},{DWARF_STACK_SIZE}" if CALLGRAPH == "dwarf" else CALLGRAPH
    with open(stderr_file, "w", encoding="utf-8") as stderr_fh:
        # Not in a with block: it outlives this function. perf, recording the component until the run stops it.
        # pylint: disable-next=consider-using-with
        proc = subprocess.Popen(
            ["perf", "record", "-p", str(pid), "-o", str(data_file),
             "--call-graph", call_graph_arg, "-F", str(FREQ), "-m", PERF_MMAP_SIZE],
            stdout=subprocess.DEVNULL,
            stderr=stderr_fh,
        )
    log(f"  perf → {name} (PID {pid}) → {data_file.name}")
    return proc


def _wait_for_count(read_count, label: str, target: int, timeout: float, listener=None,
                    *, min_idle_timeout: float = 8.0, done_predicate=None) -> bool:
    """
    Waits until read_count(), a cumulative count read from a component's counters, reaches target.

    read_count returns the count so far, or None when the counters cannot be read. A run that has stopped progressing
    is reported as stalled rather than left to wait out the timeout: once the count has risen for two seconds, the rate
    sets how long it may stand still, ten times the time the rest should take at that rate and never less than
    min_idle_timeout. done_predicate, when given, ends the wait early when it says the rest can never arrive. listener,
    when given, is read while waiting, so that the components' test events never back up.

    Returns True when the count reaches target or done_predicate says the wait is over, False on a stall or a timeout.
    """
    deadline = time.monotonic() + timeout
    idle_timeout = max(30.0, timeout * 0.10)
    seen = 0
    last_change = time.monotonic()
    rate_start = None
    calibrated = False
    log(f"Waiting for {label} to reach {target:,} (timeout {timeout:.0f}s) ...")
    while time.monotonic() < deadline:
        count = read_count()
        if count is not None:
            if count > seen:
                seen, last_change = count, time.monotonic()
                if rate_start is None:
                    rate_start = last_change
            if seen >= target:
                return True
            if done_predicate is not None and done_predicate():
                log(f"  {label}: every client session has gone -- {seen:,} of {target:,} accounted for, and the rest can only be "
                    "dropped; completing")
                return True
            if rate_start is not None and not calibrated and time.monotonic() - rate_start >= 2.0 and seen > 0:
                rate = seen / (time.monotonic() - rate_start)
                idle_timeout = max((target - seen) / rate * 10, min_idle_timeout)
                calibrated = True
                log(f"  {label}: about {rate:,.0f} a second, so a stall is called after {idle_timeout:.0f}s without progress")
            if seen > 0 and time.monotonic() - last_change >= idle_timeout:
                log(f"  WARNING: {label} stalled at {seen:,} of {target:,}")
                return False
        if listener is not None:
            venue_events.keep_reading(listener, 0.1)
        else:
            time.sleep(0.1)
    log(f"  TIMEOUT: {label} reached {seen:,} of {target:,}")
    return False


def wait_for_order_completion(metrics_port: int, total_orders: int, timeout: float, listener=None) -> bool:
    """Phase 1: wait for the matching engine to accept every order.

    Reads orders_processed_total from the ME's own metrics endpoint. The engine's Quill line
    for each accepted order is at Debug, because it costs 226 bytes per order, and a counter is
    exact where a regex over a multi-gigabyte file is merely usually right.

    A stall is reported as such rather than silently waiting out the timeout, because a
    pipeline that has stopped and a pipeline that is slow need different responses.
    """
    deadline = time.time() + timeout
    highest = 0.0
    last_progress = time.time()
    while time.time() < deadline:
        seen = read_counter(metrics_port, "orders_processed_total")
        if seen is None:
            log(f"  ME metrics endpoint on port {metrics_port} is not answering -- "
                f"is the matching engine up, and metrics enabled?")
            if listener is not None:
                venue_events.keep_reading(listener, 1.0)
            else:
                time.sleep(1.0)
            continue
        if seen > highest:
            highest, last_progress = seen, time.time()
        if seen >= total_orders:
            log(f"  ME accepted {int(seen):,} / {total_orders:,} orders")
            return True
        if time.time() - last_progress > ORDER_STALL_SECONDS:
            log(f"  ME-ORD stalled at {int(highest):,} / {total_orders:,} for "
                f"{ORDER_STALL_SECONDS:.0f}s")
            last_progress = time.time()
        if listener is not None:
            venue_events.keep_reading(listener, 0.2)
        else:
            time.sleep(0.2)

    log(f"  TIMEOUT: ME accepted {int(highest):,} / {total_orders:,}")
    return False


def wait_for_er_completion(gateway_port: int, total_orders: int, timeout: float, clients: int, listener=None) -> bool:
    """Phase 2: wait for the gateway to answer every order: a report delivered to its client, one dropped because the
    client had gone, or a refusal, as the gateway's counters say.

    This is the completion criterion, because a fix8 T command sends its orders without waiting for their reports, so
    the matching engine finishing says only that the orders went in. The wait ends early once every client has logged on
    and every one has since gone: no session remains, so any further report can only be dropped. Requiring every client
    on both counts keeps one client that connects and drops during ramp-up from ending it.

    The stall allowance is at least 120 seconds, because the reports can drain far more slowly than the orders went in.
    """
    def accounted():
        counts = read_gateway_counters(gateway_port)
        return None if counts is None else counts["sent"] + counts["dropped"] + counts["refused"]

    def all_clients_gone() -> bool:
        counts = read_gateway_counters(gateway_port)
        return counts is not None and counts["established"] >= clients and counts["lost"] >= clients

    return _wait_for_count(accounted, "reports accounted for (sent, dropped or refused)", total_orders, timeout, listener,
                           min_idle_timeout=120.0, done_predicate=all_clients_gone)


def report_completion(answered: bool, total_orders: int, seconds: float) -> None:
    """Report whether the gateway answered all @p total_orders orders, as @p answered says, and if it did, how long it
    took, @p seconds from when the clients were told to send them, and the rate that makes: the figure that compares one
    FIX load client with another."""
    if answered:
        log(f"  All {total_orders:,} orders answered {seconds:.2f}s after sending began: {total_orders / seconds:,.0f} orders/s")
    else:
        log(f"  WARNING: not all ERs accounted for before timeout — {total_orders} expected")


def terminate_clients(procs: list[subprocess.Popen], clients: int) -> None:
    """SIGKILL and reap all the FIX load clients still running (f8test ignores SIGTERM).

    Safe to call from a finally: this guarantees the clients are never orphaned,
    even when the session aborts via die() or Ctrl-C mid-wait.
    """
    for proc in procs:
        if proc.poll() is None:
            proc.kill()
    for proc in procs:
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            pass
    log(f"  All {clients} FIX load client(s) stopped")


def shutdown_processes(named_procs: list[tuple[str, subprocess.Popen]]) -> None:
    """Stop every component with SIGTERM, then SIGKILL whatever has not gone.

    SIGTERM first because a component that shuts down cleanly flushes its WAL and its log;
    a run killed outright leaves both truncated and the evidence unreadable.
    """
    log("Sending SIGTERM to all applications ...")
    for name, proc in named_procs:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
    for name, proc in named_procs:
        try:
            proc.wait(timeout=SHUTDOWN_TIMEOUT)
            log(f"  {name} exited")
        except subprocess.TimeoutExpired:
            log(f"  WARNING: {name} did not exit within {SHUTDOWN_TIMEOUT:.0f}s — sending SIGKILL")
            proc.kill()
            proc.wait()


def stop_perf_procs(perf_procs: list[tuple[str, subprocess.Popen]]) -> None:
    """Wait for each perf record to flush and close its data file.

    perf exits by itself once the process it follows dies, so this only waits. Not waiting
    leaves a truncated perf.data that reports fewer samples rather than failing to open.
    """
    log("Waiting for perf to finish writing data ...")
    # perf record exits automatically once the monitored process dies;
    # we just need to wait for it to flush and close the data file.
    # perf record does a long pass over its data file after the process it follows has gone, and a trading-day run leaves
    # about 3 GB. Killed before that finishes, it leaves a file whose header says it holds no data.
    for name, proc in perf_procs:
        try:
            proc.wait(timeout=300)
        except subprocess.TimeoutExpired:
            log(f"  WARNING: perf for {name} did not exit — killing")
            proc.kill()
            proc.wait()


def draw_round_trip(gateway: str, load_started: float, load_ended: float, perf_dir: Path) -> None:
    """Save the round trip's percentiles through the load, as a time series, beside the flame graphs.

    Drawn by pubsub_metrics.py's band chart from the gateway's order_round_trip_nanoseconds histogram, which
    Prometheus scraped during the run. perf_run.py does not start Prometheus, so when it is not running the chart is
    not drawn, and the run says so rather than leaving it out silently.
    """
    prometheus = "http://localhost:9090"
    try:
        with urllib.request.urlopen(f"{prometheus}/-/healthy", timeout=5) as response:
            healthy = response.status == 200
    except OSError:
        healthy = False
    if not healthy:
        log(f"Round-trip chart     : not drawn -- Prometheus is not running at {prometheus}; start it first "
            "(devenv.py start prometheus) to have one")
        return
    duration = max(1.0, load_ended - load_started)
    # About 150 points across the load, and never finer than the 5-second scrape interval.
    step = max(5, int(duration / 150))
    chart = perf_dir / "round_trip.png"
    result = subprocess.run(
        [sys.executable, str(Path(__file__).resolve().parent / "pubsub_metrics.py"), "--application", "pubsub", "--component", gateway,
         "--metrics", "bands", "--hist", "order_round_trip_nanoseconds", "--from", str(int(load_started) - step),
         "--to", str(int(load_ended) + step), "--step", str(step), "--save-figure", str(chart)],
        capture_output=True, text=True, check=False)
    if result.returncode == 0 and chart.is_file():
        log(f"Round-trip chart     : {chart}")
    else:
        log(f"WARNING: the round-trip chart was not drawn: {(result.stderr or result.stdout).strip()[-300:]}")


def generate_reports(app_names: list[str], perf_dir: Path) -> None:
    """Turn each captured perf.data into a text report and a flamegraph.

    Done after the venue has stopped: report generation is CPU-hungry and would otherwise
    compete with the run it is describing.
    """
    report_path = perf_dir / "report.txt"
    log(f"Generating perf reports → {perf_dir}")

    with open(report_path, "w", encoding="utf-8") as report_fh:
        for name in app_names:
            data = perf_dir / f"{name}.perf.data"
            if not data.is_file():
                log(f"  WARNING: no perf data for {name} — skipping")
                continue

            header = (
                f"{'=' * 70}\n"
                f"  {name}\n"
                f"{'=' * 70}\n"
            )
            print(header, end="")
            report_fh.write(header)

            result = subprocess.run(
                ["perf", "report", "-i", str(data), "--stdio", "--no-children"],
                capture_output=True, text=True, check=False,
            )
            if result.returncode != 0:
                log(f"  WARNING: perf report failed for {data} with exit code {result.returncode}: {result.stderr.strip()}")
                continue

            print(result.stdout)
            report_fh.write(result.stdout + "\n")

            # Flamegraph SVG
            if FLAMEGRAPH.is_dir():
                svg_path = perf_dir / f"{name}.svg"
                try:
                    script = subprocess.run(
                        ["perf", "script", "-i", str(data)],
                        capture_output=True, check=True,
                    )
                    collapse = subprocess.run(
                        [str(FLAMEGRAPH / "stackcollapse-perf.pl")],
                        input=script.stdout, capture_output=True, check=True,
                    )
                    flamegraph = subprocess.run(
                        [str(FLAMEGRAPH / "flamegraph.pl")],
                        input=collapse.stdout, capture_output=True, check=True,
                    )
                    svg_path.write_bytes(flamegraph.stdout)
                    log(f"  flamegraph: {svg_path.name}")

                    # Convert SVG → JPG via ImageMagick convert
                    jpg_path = svg_path.with_suffix(".jpg")
                    convert = subprocess.run(
                        ["convert", str(svg_path), str(jpg_path)],
                        capture_output=True, check=False,
                    )
                    if convert.returncode == 0:
                        log(f"  jpg:        {jpg_path.name}")
                    else:
                        log(f"  WARNING: SVG→JPG conversion failed for {name} "
                            f"(is ImageMagick installed?)")
                except (OSError, subprocess.CalledProcessError) as exc:
                    # A tool that is not installed, or one that failed: the flamegraph is extra, so the run goes on.
                    log(f"  WARNING: flamegraph failed for {name}: {exc}")

    log(f"Combined text report : {report_path}")
    log(f"Per-process SVGs     : {perf_dir}/*.svg")


def run_binary_load_session(bin_dir: Path, output_dir: Path, burst: int, clients: int, rate: int,
                            *, port: int, timeout: float | None = None, client_cpus: str = "") -> None:
    """
    Drive the binary order gateway with binary_load_client, the counterpart of f8test.

    Simpler than the fix8 path because the client owns both ends of the exchange: it
    knows exactly how many orders it sent and how many reports came back, so completion
    is the process exiting rather than a log-line count reaching a total. It also reports
    per-order round-trip latency, which the FIX path cannot measure from outside.

    Deliberately NOT mirrored on the FIX side: the binary gateway does not log a line per
    execution report. Adding one would import the FIX gateway's per-ER logging cost into
    the very measurement meant to compare them.

    @p timeout bounds the client's run; when it is None, it is ORDER_TIMEOUT for every thousand orders, up to
    MAX_ORDER_TIMEOUT. callgrind_run.py gives a longer one, since its profiled components run many times slower.
    The client runs on the CPUs @p client_cpus (see client_command).
    """
    total_orders = clients * burst * ORDERS_PER_BURST
    log(f"=== Starting binary_load_client, {clients} session(s), {burst} burst(s) each "
        f"({total_orders} orders total) ===")

    command = client_command([
        str(bin_dir / "binary_load_client"),
        "--host", BINARY_GATEWAY_HOST,
        "--port", str(port),
        "--comp-id-prefix", BINARY_LOAD_COMP_ID_PREFIX,
        "--password", BINARY_LOAD_PASSWORD,
        "--sessions", str(clients),
        "--orders-per-burst", str(ORDERS_PER_BURST),
        "--bursts", str(burst),
    ], client_cpus)
    if rate > 0:
        command += ["--rate", str(rate)]
        log(f"  rate limited to {rate} orders/s per session "
            f"({rate * clients} offered venue-wide) -- measuring service latency")
    else:
        log("  no rate limit -- measuring peak throughput; reported latency is "
            "queueing-dominated")

    if timeout is None:
        timeout = min(ORDER_TIMEOUT * max(1, burst * clients), MAX_ORDER_TIMEOUT)
    try:
        result = subprocess.run(command, timeout=timeout, check=False,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    except subprocess.TimeoutExpired:
        die(f"binary_load_client did not finish within {timeout:.0f}s")

    # Echo it and keep a copy. The client's throughput and latency figures are the whole
    # point of the run, and they used to exist only on the console -- so a run whose output
    # was not teed left its perf artefacts behind but none of its measurements.
    summary_file = output_dir / "binary_load_client.txt"
    summary_file.write_text(result.stdout or "")
    for line in (result.stdout or "").splitlines():
        log(f"  {line}")
    log(f"  load client output saved to {summary_file}")

    if result.returncode != 0:
        die(f"binary_load_client reported failure (exit {result.returncode}) -- "
            f"not every order was acknowledged")
    log("  binary_load_client completed: every order acknowledged")




# ── Resource monitor ──────────────────────────────────────────────────────────
#
# Samples every component's memory to a CSV during the run, flushing each sample.
#
# Written because a run died of memory exhaustion leaving no trace of it: the matching
# engine was OOM-killed at 9.9 GB and the only quantity that tracked the approach was
# book_size, which lived in a log line rather than a metric. The framework's
# handler_for_pool_exhausted callbacks did fire elsewhere, but the order book is a
# tsl::robin_map on std::allocator -- it never passes through the pool or slab allocators,
# so the single largest consumer in the venue is invisible to them.
#
# Flushed every sample, deliberately: the file is only useful if it survives the crash it
# is meant to explain. A buffered writer would lose exactly the last few seconds that
# matter.

RESOURCE_SAMPLE_SECONDS = 5.0


def _read_process_memory(pid: int) -> tuple[int, int, int] | None:
    """Return (rss_kb, vsz_kb, threads) for a pid, or None once it has gone."""
    try:
        status = Path(f"/proc/{pid}/status").read_text(encoding="utf-8")
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return None
    rss = vsz = threads = 0
    for line in status.splitlines():
        if line.startswith("VmRSS:"):
            rss = int(line.split()[1])
        elif line.startswith("VmSize:"):
            vsz = int(line.split()[1])
        elif line.startswith("Threads:"):
            threads = int(line.split()[1])
    return rss, vsz, threads


def _read_system_memory() -> tuple[int, int]:
    """Return (MemAvailable_kb, SwapFree_kb) -- how close the machine is to the OOM killer."""
    available = swap_free = 0
    try:
        for line in Path("/proc/meminfo").read_text(encoding="utf-8").splitlines():
            if line.startswith("MemAvailable:"):
                available = int(line.split()[1])
            elif line.startswith("SwapFree:"):
                swap_free = int(line.split()[1])
    except OSError:
        pass
    return available, swap_free


def start_resource_monitor(named_procs: list, output_dir: Path):
    """Sample component memory to resource_usage.csv until the returned stop() is called.

    Also reports a component whose pid disappears. perf_run used to check liveness only at
    start-up, so a matching engine that died 55 minutes in went unnoticed and the run
    reported a misleading reason for failing.
    """

    path = output_dir / "resource_usage.csv"
    # Not in a with block: it outlives this function. Written to throughout the run, and closed at its end.
    # pylint: disable-next=consider-using-with
    handle = open(path, "w", encoding="utf-8", buffering=1)  # line buffered
    handle.write("epoch,time,component,pid,rss_kb,vsz_kb,threads,mem_available_kb,swap_free_kb\n")
    stop_event = threading.Event()
    seen_dead: set = set()

    def sample() -> None:
        while not stop_event.is_set():
            available, swap_free = _read_system_memory()
            now = time.time()
            stamp = datetime.now().strftime("%H:%M:%S")
            for name, proc in named_procs:
                memory = _read_process_memory(proc.pid)
                if memory is None:
                    if name not in seen_dead:
                        seen_dead.add(name)
                        log(f"  RESOURCE MONITOR: {name} (pid {proc.pid}) is GONE at {stamp} "
                            f"-- recorded in {path.name}")
                        handle.write(f"{now:.1f},{stamp},{name},{proc.pid},,,,"
                                     f"{available},{swap_free}\n")
                    continue
                rss, vsz, threads = memory
                handle.write(f"{now:.1f},{stamp},{name},{proc.pid},{rss},{vsz},{threads},"
                             f"{available},{swap_free}\n")
            handle.flush()
            stop_event.wait(RESOURCE_SAMPLE_SECONDS)

    thread = threading.Thread(target=sample, name="resource_monitor", daemon=True)
    thread.start()
    log(f"  resource monitor sampling every {RESOURCE_SAMPLE_SECONDS:.0f}s -> {path}")

    def stop() -> None:
        stop_event.set()
        thread.join(timeout=RESOURCE_SAMPLE_SECONDS + 2.0)
        handle.close()

    return stop

# ── Trading-day profile ───────────────────────────────────────────────────────
#
# A run shaped like a trading day rather than a flat rate: quiet periods, steady
# activity, short bursts and at least one sustained hour. See
# docs/operations/trading_day_load.md for why, and for what each phase is meant to find.
#
# Phase rates are FRACTIONS of a ceiling measured on this machine, never absolute
# orders/second, so the same profile means the same thing on a different box.



def parse_duration_seconds(text: str) -> float:
    """Parse '90s', '4m', '1h' into seconds."""
    units = {"s": 1.0, "m": 60.0, "h": 3600.0}
    cleaned = str(text).strip().lower()
    for unit, multiplier in units.items():
        if cleaned.endswith(unit):
            try:
                return float(cleaned[:-1]) * multiplier
            except ValueError:
                break
    try:
        return float(cleaned)
    except ValueError:
        die(f"cannot read '{text}' as a duration: use 90s, 4m or 1h")
    return 0.0  # unreachable; die() exits


def validate_profile(profile: dict, sessions: int) -> tuple[dict, list[dict]]:
    """Check a profile is runnable and return its (run settings, resolved phases).

    Refuses rather than warns, and names the offending phase. A profile that runs but
    produces phases too short to appear on the latency chart wastes the whole run, and
    the fault is invisible until someone tries to read the result -- the same reason the
    coverage baseline refuses a ceiling that sits on no bucket bound.
    """
    run = profile.get("run", {})
    ceiling = run.get("ceiling_orders_per_second")
    if not ceiling:
        die("profile [run] needs ceiling_orders_per_second -- measure it with --probe first,\n"
            "       or the phase fractions mean nothing on this machine")

    compression = float(run.get("compression", 1.0))
    if compression < 1.0:
        die(f"[run] compression must be at least 1.0, got {compression}")

    step_seconds = float(run.get("chart_step_seconds", 30))
    minimum_samples = int(run.get("minimum_samples", 6))
    minimum_phase_seconds = step_seconds * minimum_samples

    phases = profile.get("phase", [])
    if not phases:
        die("profile declares no [[phase]] entries")

    resolved = []
    for index, phase in enumerate(phases):
        name = phase.get("name", f"phase {index + 1}")
        if "duration" not in phase:
            die(f"phase '{name}' has no duration")
        seconds = parse_duration_seconds(phase["duration"])
        # Compression applies ONLY to phases that opt in -- the quiet ones. Bursts and
        # the sustained phase keep their real durations, because their durations ARE the
        # thing being tested.
        if phase.get("compressible", False):
            seconds /= compression
        if seconds < minimum_phase_seconds:
            die(f"phase '{name}' is {seconds:.0f}s after compression, below the "
                f"{minimum_phase_seconds:.0f}s floor\n"
                f"       ({minimum_samples} samples at a {step_seconds:.0f}s chart step). "
                f"Lengthen it, mark it not compressible,\n"
                f"       or lower [run] compression.")

        cancel_ratio = float(phase.get("cancel_ratio", 0.0))
        if not 0.0 <= cancel_ratio <= 1.0:
            die(f"phase '{name}' has cancel_ratio {cancel_ratio}; it must be between 0 and 1.\n"
                f"       The book grows only from new orders and shrinks only from cancels, so a\n"
                f"       sustained rate above the arrival rate would drain it and then have\n"
                f"       nothing left to cancel.")

        fraction = float(phase.get("rate", 0.0))
        if fraction <= 0.0:
            die(f"phase '{name}' has rate {fraction}; it must be a positive "
                f"fraction of the ceiling")
        aggregate = fraction * float(ceiling)
        per_session = max(1, int(round(aggregate / max(1, sessions))))

        resolved.append({
            "name": name,
            "pattern": phase.get("pattern", "steady"),
            "seconds": seconds,
            "rate_fraction": fraction,
            "aggregate_rate": aggregate,
            "per_session_rate": per_session,
            "compressed": bool(phase.get("compressible", False)),
            "micro_burst": phase.get("micro_burst"),
            "cancel_ratio": float(phase.get("cancel_ratio", 0.0)),
        })

    total = sum(entry["seconds"] for entry in resolved)
    log(f"profile: {len(resolved)} phase(s), {total / 60.0:.0f} minutes, "
        f"ceiling {ceiling} orders/s, compression {compression}x")
    return run, resolved


def phase_order_count(phase: dict, sessions: int) -> int:
    """The orders one resolved phase sends: whole bursts for each session, as run_profile_phase sends them."""
    bursts = max(1, int(round(phase["per_session_rate"] * phase["seconds"] / ORDERS_PER_BURST)))
    return bursts * ORDERS_PER_BURST * sessions


def profile_new_orders(profile_path: Path, sessions: int) -> int:
    """The new orders a profile sends: each phase's, as the phase sends them."""
    _run_settings, phases = validate_profile(read_toml(profile_path), sessions)
    return sum(phase_order_count(phase, sessions) for phase in phases)


def check_profile_fits_the_record_of_commands(prefix: Path, profile_path: Path, sessions: int) -> None:
    """Refuse a profile that sends more new orders than either deployed sequencer takes in a day.

    Before the leading sequencer accepts a command it checks that the command is not already in the WAL, using a table
    holding an entry for each new order of the day and one for its first cancel. Its size is the venue's daily capacity
    for new orders, [commands] most_new_orders_in_a_day in each sequencer's configuration, and a command the full table
    cannot settle is refused (docs/availability/the_record_of_commands_never_stops_trading.md). A profile larger than
    that cannot finish, and nothing in the run would say why until the venue began refusing part way through, so the
    run is refused before anything is started.
    """
    orders = profile_new_orders(profile_path, sessions)
    for sequencer in ("sequencer_primary", "sequencer_secondary"):
        config = prefix / "etc" / "sequencer" / f"{sequencer}.toml"
        capacity = read_toml(config).get("commands", {}).get("most_new_orders_in_a_day")
        if capacity is None:
            die(f"{config} sets no [commands] most_new_orders_in_a_day, so whether {profile_path.name} fits cannot be checked")
        if orders > int(capacity):
            die(f"{profile_path.name} sends {orders:,} new orders, more than the {int(capacity):,} that {sequencer} takes in a day\n"
                f"       ([commands] most_new_orders_in_a_day in {config}). Raise most_new_orders_in_a_day in the environment\n"
                f"       file and deploy again, or send fewer orders.")
        log(f"  {profile_path.name} sends {orders:,} new orders; {sequencer} takes {int(capacity):,} in a day "
            f"({orders / int(capacity):.0%} used)")


def check_profile_fits_the_load_firms_share(prefix: Path, profile_path: Path, sessions: int) -> None:
    """Refuse a profile that sends more new orders than the share of the firm the load client's comp ids belong to.

    Each firm may place at most its share of new orders in a day, from all its comp ids together, and the leading
    sequencer refuses the rest (docs/availability/the_record_of_commands_never_stops_trading.md, section 5). The shares
    are read from etc/sequencer/firm_shares.toml, so this is called after the credentials are exported.
    """
    orders = profile_new_orders(profile_path, sessions)
    shares_file = prefix / "etc" / "sequencer" / "firm_shares.toml"
    shares = read_toml(shares_file)
    firm_of = {entry["comp_id"]: entry["firm_id"] for entry in shares.get("comp_id", [])}
    share_of = {entry["firm_id"]: entry.get("most_new_orders_in_a_day") for entry in shares.get("firm", [])}
    default = read_toml(prefix / "etc" / "sequencer" / "sequencer_primary.toml").get("commands", {}).get("default_firm_new_orders_in_a_day")
    first_comp_id = f"{BINARY_LOAD_COMP_ID_PREFIX}-1" if sessions > 1 else BINARY_LOAD_COMP_ID_PREFIX
    firm = firm_of.get(first_comp_id)
    share = share_of.get(firm) if firm is not None else None
    if share is None:
        share = default
    if share is None:
        die(f"neither {shares_file} nor the sequencer's configuration gives a share for {first_comp_id}'s firm")
    if orders > int(share):
        die(f"{profile_path.name} sends {orders:,} new orders, more than the {int(share):,} share of firm {firm or first_comp_id}, "
            f"which the load client's comp ids belong to.\n"
            f"       Raise the firm's most_new_orders_in_a_day in the database, or send fewer orders.")
    log(f"  {profile_path.name} sends {orders:,} new orders; firm {firm or first_comp_id}'s share is {int(share):,} "
        f"({orders / int(share):.0%} used)")


def run_profile_phase(bin_dir: Path, output_dir: Path, phase: dict, sessions: int,
                      port: int, *, manifest: list[dict], first_cl_ord_id: int, client_cpus: str) -> int:
    """Run one phase, appending its actual timings to the manifest.

    One binary_load_client invocation per phase. That means a logon at each phase
    boundary, which is visible on the chart and recorded here so it is not misread as
    part of the phase's own behaviour -- the client has no way to change rate in flight.

    Each phase is given a ClOrdID offset past every id the run has used so far, and
    returns the new high-water mark. Without it every phase starts numbering at 1, the
    matching engine rejects the repeats as duplicates, and a rejected order produces NO
    round-trip observation -- so the phases look like they delivered load while measuring
    nothing at all. That cost a whole 83-minute run: 5,256,000 of 8,632,000 orders were
    rejected and four of seven phases recorded no latency whatever.
    """
    per_session = phase["per_session_rate"]
    bursts = max(1, int(round(per_session * phase["seconds"] / ORDERS_PER_BURST)))
    orders = phase_order_count(phase, sessions)

    log(f"--- phase '{phase['name']}' ({phase['pattern']}): "
        f"{phase['seconds']:.0f}s at {phase['aggregate_rate']:.0f} orders/s aggregate "
        f"({per_session}/s x {sessions} sessions, {orders} orders"
        f"{', cancel ratio ' + str(phase['cancel_ratio']) if phase.get('cancel_ratio') else ''}) ---")

    command = client_command([
        str(bin_dir / "binary_load_client"),
        "--host", BINARY_GATEWAY_HOST,
        "--port", str(port),
        "--comp-id-prefix", BINARY_LOAD_COMP_ID_PREFIX,
        "--password", BINARY_LOAD_PASSWORD,
        "--sessions", str(sessions),
        "--orders-per-burst", str(ORDERS_PER_BURST),
        "--bursts", str(bursts),
        "--rate", str(per_session),
        "--first-cl-ord-id", str(first_cl_ord_id),
    ], client_cpus)
    if phase.get("cancel_ratio", 0.0) > 0.0:
        command += ["--cancel-ratio", str(phase["cancel_ratio"])]

    started = time.time()
    # Generous: the phase should take `seconds`, but a saturated venue makes the client
    # take longer, and cutting it off would look like a client fault rather than the
    # finding it is.
    timeout = phase["seconds"] * 3 + 120
    try:
        result = subprocess.run(command, timeout=timeout, check=False,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        returncode, out = result.returncode, result.stdout or ""
    except subprocess.TimeoutExpired:
        returncode, out = 124, f"phase timed out after {timeout:.0f}s"
    finished = time.time()

    (output_dir / f"phase_{len(manifest) + 1:02d}_{phase['name'].replace(' ', '_')}.txt"
     ).write_text(out)

    manifest.append({
        "name": phase["name"],
        "pattern": phase["pattern"],
        "planned_seconds": round(phase["seconds"], 1),
        "actual_seconds": round(finished - started, 1),
        "start_epoch": round(started, 3),
        "end_epoch": round(finished, 3),
        "aggregate_rate": round(phase["aggregate_rate"], 1),
        "orders_offered": orders,
        "exit_code": returncode,
    })
    write_manifest(output_dir, manifest)

    elapsed = finished - started
    log(f"    took {elapsed:.0f}s (planned {phase['seconds']:.0f}s), exit {returncode}, "
        f"ClOrdIDs {first_cl_ord_id + 1}..{first_cl_ord_id + bursts * ORDERS_PER_BURST}")
    if elapsed > phase["seconds"] * 1.25:
        log(f"    NOTE: overran by {elapsed - phase['seconds']:.0f}s -- the venue did not "
            f"keep up with the offered rate. That is a finding, not a harness fault.")
    if returncode != 0:
        log(f"    WARNING: load client exited {returncode}; continuing so later phases "
            f"still run. The manifest records it.")
    # Per SESSION, because each session numbers its own ClOrdIDs independently.
    return first_cl_ord_id + bursts * ORDERS_PER_BURST


def write_manifest(output_dir: Path, manifest: list[dict]) -> None:
    """Write the phase manifest after every phase, so a run that dies still has one.

    This is what lets the latency chart and a perf capture be read against the phases:
    without the wall-clock boundaries, a feature on the chart cannot be attributed to the
    phase that caused it.
    """

    (output_dir / "trading_day_manifest.json").write_text(
        json.dumps({"phases": manifest}, indent=2) + "\n")


def run_trading_day(bin_dir: Path, output_dir: Path, profile_path: Path, sessions: int,
                    port: int, *, client_cpus: str) -> list[dict]:
    """Run a whole trading-day profile, phase by phase, with the load client on the CPUs @p client_cpus (see
    client_command)."""
    profile = read_toml(profile_path)
    _run_settings, phases = validate_profile(profile, sessions)

    log(f"=== Trading day: {len(phases)} phases from {profile_path.name} ===")
    manifest: list[dict] = []
    next_cl_ord_id = 0
    for phase in phases:
        next_cl_ord_id = run_profile_phase(bin_dir, output_dir, phase, sessions, port,
                                           manifest=manifest, first_cl_ord_id=next_cl_ord_id, client_cpus=client_cpus)

    total = sum(entry["actual_seconds"] for entry in manifest)
    log(f"=== Trading day complete: {total / 60.0:.1f} minutes across {len(manifest)} phases ===")
    log(f"    manifest: {output_dir / 'trading_day_manifest.json'}")
    return manifest



# ── Ground truth from the metrics endpoint, not the log ───────────────────────
#
# Every component serves its own /metrics on a port in its deployed config, so this
# needs no Prometheus -- just an HTTP GET at the component.
#
# The matching engine's Quill line for each accepted order ("accepted NOS OrderID=ME-ORD-")
# is at Debug, because one line per order is 226 bytes and a real venue's 30-40 million
# orders a day would make 7-10 GB of it. orders_processed_total
# is incremented at exactly the same point in the code -- after the book emplace,
# deliberately excluding the replay path, the follower path and duplicate rejections --
# so this is the same fact, counted rather than parsed.

def component_metrics_port(prefix: Path, directory: str, component: str) -> int:
    """Read a component's metrics listen port from its deployed configuration.

    The [metrics] section's listen_port, not the first listen_port in the file: the
    network listener comes earlier and picking it up silently queries the wrong port.
    """
    config = prefix / "etc" / directory / f"{component}.toml"
    if not config.is_file():
        die(f"{component} config not found: {config}")
    in_metrics = False
    for line in config.read_text().splitlines():
        stripped = line.strip()
        if stripped.startswith("["):
            in_metrics = stripped.startswith("[metrics]")
            continue
        if in_metrics:
            match = re.match(r"listen_port\s*=\s*(\d+)", stripped)
            if match:
                return int(match.group(1))
    die(f"no [metrics] listen_port in {config}")
    return 0  # unreachable; die() exits


def read_counters(port: int, metrics: list, timeout: float = 2.0):
    """Return a component's counters, by name, from one reading of its metrics endpoint, or None if it cannot be read.

    None rather than zeros on failure, deliberately: a component that is down and a component that has counted nothing
    are different findings, and a caller waiting for a count to rise must not mistake the first for the second. A
    counter the component does not publish reads as zero. Each is summed across its label sets.
    """
    try:
        with urllib.request.urlopen(f"http://127.0.0.1:{port}/metrics", timeout=timeout) as response:
            body = response.read().decode("utf-8", errors="replace")
    except (urllib.error.URLError, OSError):
        return None
    totals = {metric: 0.0 for metric in metrics}
    for line in body.splitlines():
        if line.startswith("#"):
            continue
        name = line.split("{", 1)[0].split(" ", 1)[0]
        if name not in totals:
            continue
        parts = line.rsplit(" ", 1)
        if len(parts) == 2:
            try:
                totals[name] += float(parts[1])
            except ValueError:
                continue
    return totals


def read_counter(port: int, metric: str, timeout: float = 2.0):
    """Return one of a component's counters, or None if its metrics endpoint cannot be read. See read_counters."""
    totals = read_counters(port, [metric], timeout)
    return None if totals is None else totals[metric]


def read_gateway_counters(port: int):
    """Return the gateway's counters, by the short names of GATEWAY_COUNTERS, as integers, or None if they cannot be read."""
    totals = read_counters(port, list(GATEWAY_COUNTERS.values()))
    if totals is None:
        return None
    return {short: int(totals[metric]) for short, metric in GATEWAY_COUNTERS.items()}


def wait_for_fix_logons(gateway_port: int, expected: int, timeout: float, listener=None,
                        client_procs: list[subprocess.Popen] | None = None) -> int:
    """Wait until the gateway's counter says `expected` FIX sessions have logged on.

    Returns the number established, which is `expected` on success and fewer on timeout, or as soon as one of the FIX
    test clients @p client_procs has exited without its session being established: it could not connect, or its logon
    was refused, and waiting longer would not bring its session.

    Counted at the gateway rather than at the clients because the gateway is the authority on whether a session exists:
    f8test's own output says it sent a Logon, not that the venue accepted it. The gateway counts a session once its
    member has been authenticated.
    """
    deadline = time.monotonic() + timeout
    seen = 0
    while time.monotonic() < deadline:
        counts = read_gateway_counters(gateway_port)
        if counts is not None:
            seen = counts["established"]
            if seen >= expected:
                log(f"  All {expected} FIX session(s) established")
                return seen
        if client_procs and any(proc.poll() is not None for proc in client_procs):
            log("  ERROR: a FIX test client exited before every FIX session was established")
            return seen
        if listener is not None:
            venue_events.keep_reading(listener, 0.25)
        else:
            time.sleep(0.25)
    return seen


@dataclass
class FixLoad:
    """What a run of FIX load needs besides its clients: the metrics ports the waits read, the thousands of orders each
    client sends, the directory the clients' output goes to, or None to discard it, the listener for the components'
    test events, the CPUs the clients run on, and the time limits."""
    me_metrics_port: int
    gateway_metrics_port: int
    burst: int
    client_log_dir: Path | None
    listener: object
    client_cpus: str = ""
    logon_timeout: float = FIX8_LOGON_TIMEOUT
    order_timeout: float | None = None

    def completion_timeout(self, clients: int) -> float:
        """The limit on each of the two waits for completion: order_timeout when given, otherwise ORDER_TIMEOUT for
        every thousand orders the @p clients clients send, up to MAX_ORDER_TIMEOUT."""
        if self.order_timeout is not None:
            return self.order_timeout
        return min(ORDER_TIMEOUT * max(1, self.burst * clients), MAX_ORDER_TIMEOUT)


def run_fix_load(fix_client: str, load: FixLoad, prefix: Path, instance: str, clients: int) -> None:
    """Send the FIX load @p load to instance @p instance of the FIX gateway under @p prefix, from @p clients sessions,
    each a comp id of its own, with the client @p fix_client: f8test or the Python FIX client."""
    comp_ids = fix8_comp_ids(clients)
    if fix_client == "python":
        run_python_fix_session(load, comp_ids, gateway_listen_port(prefix, "fix", instance))
    else:
        run_fix8_session(load, [fix8_config_for_client(prefix, instance, comp_id) for comp_id in comp_ids])


def run_fix8_session(load: FixLoad, fix8_configs: list[str]) -> None:
    """
    Start one f8test process for each config in @p fix8_configs, wait for the gateway to confirm every FIX session is
    established, then send load.burst 'T' commands to each (each T = 1000 NOS).

    Two-phase completion:
      Phase 1 — wait for the leading matching engine's orders_processed_total to reach the orders sent.
      Phase 2 — wait for the gateway's counters to say every order was answered.  fix8 T commands
                 fire NOS messages without waiting for ERs, so only phase 2
                 measures true round-trip throughput.

    fix8 clients are kept alive through both phases so the gateway can deliver
    ERs.  They are killed only after phase 2 completes (or times out).
    """
    clients = len(fix8_configs)
    burst = load.burst
    total_orders = clients * burst * 1000
    log(f"=== Starting {clients} fix8 client(s), {burst} T burst(s) each "
        f"({total_orders} orders total) ===")

    # Client output is discarded by default and captured only on request. f8test echoes
    # every message, which is about 5 MB per client per run: writing that during a timed run
    # makes the load generator do disk I/O it would not otherwise do, and the load generator
    # is what sets the offered rate. Since a client that fails to log on is now caught before
    # any order is sent, the logs are needed only to explain WHY one failed -- which is a
    # deliberate second run with --client-logs, not something every run should pay for.
    if load.client_log_dir is not None:
        load.client_log_dir.mkdir(parents=True, exist_ok=True)

    procs: list[subprocess.Popen] = []
    log_handles: list = []
    for i in range(clients):
        if load.client_log_dir is not None:
            client_log = load.client_log_dir / f"f8test_client_{i + 1}.log"
            # Handle deliberately left open: the child needs it for its whole lifetime, and
            # the children outlive this loop. Closed in the finally block below.
            stdout_target = client_log.open("w")
            log_handles.append(stdout_target)
            destination = client_log.name
        else:
            stdout_target = subprocess.DEVNULL
            destination = "discarded (--client-logs to capture)"
        # One config per client, each naming that client's own comp id: concurrent
        # clients are separate sessions, not one session opened many times.
        # Not in a with block: it outlives this function. The load client, which runs for the whole phase and is waited for at its end.
        # pylint: disable-next=consider-using-with
        proc = subprocess.Popen(
            client_command([str(FIX8_BIN), "-c", fix8_configs[i], "-N", "GW1"], load.client_cpus),
            cwd=str(FIX8_DIR),
            stdin=subprocess.PIPE,
            stdout=stdout_target,
            stderr=subprocess.STDOUT,
        )
        procs.append(proc)
        log(f"  client {i + 1} of {clients}: f8test PID {proc.pid} → {destination}")

    # The clients are launched; from here everything runs under try/finally so a
    # die() or Ctrl-C mid-wait never orphans a fix8 client.
    try:
        # Wait for the gateway to report every session established, rather than sleeping a
        # fixed interval and hoping. A blind sleep here produced a run in which one of four
        # clients had not finished its SCRAM handshake when the T commands were written: it
        # sent nothing, the run came up 5,000 orders short, and -- because the shortfall was
        # then reported as ERs lost in the pipeline -- it looked like the venue had dropped
        # them. The venue had processed every order it received.
        established = wait_for_fix_logons(load.gateway_metrics_port, clients, load.logon_timeout, load.listener, procs)
        if established < clients:
            die(f"only {established} of {clients} FIX session(s) established within "
                f"{load.logon_timeout:.0f}s -- not sending orders, as the run could not be "
                f"complete. See the f8test client logs in the perf output directory.")

        log(f"  Sending {burst} T command(s) to each of {clients} client(s) ...")
        sending_started = time.monotonic()
        for i, proc in enumerate(procs):
            try:
                # The key alone: f8test takes every key as a command, so a newline after it is one it does not know.
                for _ in range(burst):
                    proc.stdin.write(b"T")
                proc.stdin.flush()
            except BrokenPipeError:
                die(f"f8test client {i + 1} stdin pipe broke before T commands were sent")

        timeout = load.completion_timeout(clients)

        # Phase 1: matching engine intake.  A progress indicator only: a stall here does not mean
        # orders are lost, since the gateway's answers are the end-to-end signal.
        nos_ok = wait_for_order_completion(load.me_metrics_port, total_orders, timeout, load.listener)
        if not nos_ok:
            log(f"  ME-ORD live count did not reach {total_orders:,} — "
                f"pipeline still draining; proceeding to ER phase (authoritative)")
        else:
            log(f"  All {total_orders:,} NOS confirmed by the matching engine's orders_processed_total")

        # Phase 2: full round-trip — wait for gateway to account for all ERs
        # (delivered or dropped for a disconnected client). Same timeout budget.
        er_ok = wait_for_er_completion(load.gateway_metrics_port, total_orders, timeout, clients, load.listener)
        report_completion(er_ok, total_orders, time.monotonic() - sending_started)
    finally:
        log("  Terminating fix8 client(s) with SIGKILL ...")
        terminate_clients(procs, clients)
        for handle in log_handles:
            handle.close()


def run_python_fix_session(load: FixLoad, comp_ids: list[str], port: int) -> None:
    """Start one Python FIX client for each comp id in @p comp_ids, each sending load.burst thousand orders to the FIX
    gateway listening on @p port, and wait until the gateway has answered every order.

    Each client sends its orders as soon as its own logon is accepted, so sending begins with the first logon rather
    than, as with f8test, once every session is established. Each client's output goes to load.client_log_dir, or to a
    temporary directory when that is None, and each client's offered and answered rates and the time its sends waited
    for the socket are reported from it at the end. The waits are those of run_fix8_session: every session
    established, the leading matching engine's orders_processed_total, then the gateway's counters saying every order
    was answered. A client then logs out and exits by itself; one that has not within FIX_CLIENT_EXIT_TIMEOUT is killed,
    and a client exiting with a status other than 0 stops the run, since its load was not what was asked for.
    """
    clients = len(comp_ids)
    total_orders = clients * load.burst * ORDERS_PER_BURST
    log(f"=== Starting {clients} Python FIX client(s), {load.burst * ORDERS_PER_BURST:,} orders each "
        f"({total_orders:,} orders total) ===")
    sending_started = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="fix_file_client_") as scratch:
        started = _PythonFixClients(load.client_log_dir if load.client_log_dir is not None else Path(scratch))
        try:
            _run_python_fix_clients(load, comp_ids, port, started, sending_started)
        finally:
            terminate_clients(started.procs, clients)
            for handle in started.log_handles:
                handle.close()
        _report_python_fix_clients(comp_ids, started.output_dir)


@dataclass
class _PythonFixClients:
    """The Python FIX clients of one run: the directory their output goes to, their processes, and the handles of their
    output files, which run_python_fix_session closes when the clients have exited or been killed."""

    output_dir: Path
    procs: list[subprocess.Popen] = field(default_factory=list)
    log_handles: list = field(default_factory=list)


def _run_python_fix_clients(load: FixLoad, comp_ids: list[str], port: int, started: _PythonFixClients,
                            sending_started: float) -> None:
    """Start the Python FIX clients run_python_fix_session describes, recording each in @p started; then wait for the
    gateway to answer every order and for the clients to exit."""
    clients = len(comp_ids)
    total_orders = clients * load.burst * ORDERS_PER_BURST
    for comp_id in comp_ids:
        started.procs.append(_start_python_fix_client(load, comp_id, port, started))
    established = wait_for_fix_logons(load.gateway_metrics_port, clients, load.logon_timeout, load.listener, started.procs)
    if established < clients:
        die(f"only {established} of {clients} FIX session(s) established within {load.logon_timeout:.0f}s; "
            f"see the clients' output in {started.output_dir}")
    timeout = load.completion_timeout(clients)
    if wait_for_order_completion(load.me_metrics_port, total_orders, timeout, load.listener):
        log(f"  All {total_orders:,} NOS confirmed by the matching engine's orders_processed_total")
    if not wait_for_er_completion(load.gateway_metrics_port, total_orders, timeout, clients, load.listener):
        die(f"the gateway did not answer all {total_orders:,} orders within the time allowed")
    report_completion(True, total_orders, time.monotonic() - sending_started)
    _wait_for_python_fix_clients_to_exit(comp_ids, started.procs)


def _start_python_fix_client(load: FixLoad, comp_id: str, port: int, started: _PythonFixClients) -> subprocess.Popen:
    """Start the Python FIX client that logs on to @p port as @p comp_id and sends load.burst thousand orders, writing
    its output to a file in started.output_dir whose handle is added to started.log_handles, and return its
    process. The client writes a few lines in all, its logon, progress and summary, so the file costs nothing to write."""
    orders = load.burst * ORDERS_PER_BURST
    command = [sys.executable, str(FIX_FILE_CLIENT), "--host", "127.0.0.1", "--port", str(port),
               "-D", f"compid={comp_id}", "-D", f"password={FIX_LOAD_PASSWORD}", "-D", f"count={orders}",
               "--send-timeout-seconds", str(FIX_CLIENT_SEND_TIMEOUT), "--colour", "never", "--progress-interval", str(orders),
               str(FIX_LOAD_ORDERS)]
    started.output_dir.mkdir(parents=True, exist_ok=True)
    client_log = started.output_dir / f"fix_file_client_{comp_id}.log"
    stdout_target = client_log.open("w")
    started.log_handles.append(stdout_target)
    # Not in a with block: it outlives this function, and is waited for or killed by run_python_fix_session.
    # pylint: disable-next=consider-using-with
    proc = subprocess.Popen(client_command(command, load.client_cpus), stdin=subprocess.DEVNULL, stdout=stdout_target,
                            stderr=subprocess.STDOUT)
    log(f"  {comp_id}: fix_file_client PID {proc.pid} → {client_log}")
    return proc


def _report_python_fix_clients(comp_ids: list[str], output_dir: Path) -> None:
    """Report, from the summary each Python FIX client wrote to @p output_dir, its offered and answered rates and how
    much its sends waited for the socket. Waiting sends show that the gateway pushed back on the client: it stopped
    reading because it could not keep up, which is what a saturation run must show."""
    for comp_id in comp_ids:
        text = (output_dir / f"fix_file_client_{comp_id}.log").read_text(encoding="utf-8", errors="replace")
        figures = _FIX_CLIENT_FIGURES.search(text)
        if figures is None:
            log(f"  {comp_id}: the client wrote no summary")
            continue
        offered, answered, send_seconds, waited = figures.groups()
        log(f"  {comp_id}: offered {int(offered):,} orders/s, answered {int(answered):,} orders/s; "
            f"{int(waited):,} sends waited for the socket, {float(send_seconds):.2f}s in all")


def _wait_for_python_fix_clients_to_exit(comp_ids: list[str], procs: list[subprocess.Popen]) -> None:
    """Wait up to FIX_CLIENT_EXIT_TIMEOUT for every client in @p procs, the one for each comp id in @p comp_ids, to log
    out and exit, and stop the run if one has not, or has exited with a status other than 0."""
    deadline = time.monotonic() + FIX_CLIENT_EXIT_TIMEOUT
    for comp_id, proc in zip(comp_ids, procs):
        try:
            status = proc.wait(timeout=max(0.0, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            die(f"{comp_id}'s client did not log out and exit within {FIX_CLIENT_EXIT_TIMEOUT:.0f}s of its last answer")
        if status != 0:
            die(f"{comp_id}'s client exited with status {status}; run again with --client-logs to see why")
    log(f"  All {len(procs)} Python FIX client(s) logged out and exited with status 0")

def main() -> None:
    """Parse the arguments, run the venue and the load, and report what happened."""
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    add_load_arguments(parser)
    parser.add_argument("--client-logs", action="store_true",
                        help="Capture f8test client output to <prefix>/log/f8test_client_N.log. "
                             "Off by default: f8test echoes every message (~5 MB per client per "
                             "run), and making the load generator do that I/O during a timed run "
                             "perturbs the offered rate. Use it to diagnose a failed logon.")
    parser.add_argument("--gateway-instance", choices=["a", "b"], default="a",
                        help="Which instance of the chosen gateway to drive and profile "
                             "(default: a). Every instance of both protocols is launched "
                             "either way, so the process set and therefore the machine's load "
                             "is the same whichever is measured. The load generator is pointed "
                             "at the chosen instance's listen port, read from its deployed "
                             "configuration.")
    parser.add_argument("--profile", metavar="PATH",
                        help="Run a trading-day load profile instead of a flat rate: quiet "
                             "periods, bursts and a sustained phase, driven from a TOML file. "
                             "Binary gateway only, since the FIX load client has no rate "
                             "control. See docs/operations/trading_day_load.md.")
    parser.add_argument("--rate", type=int, default=0,
                        help="Orders per second per session (binary gateway only).  Omit for a "
                             "throughput test, which offers load faster than the pipeline "
                             "drains so the latency figures are queueing-dominated.  Set a "
                             "sustainable rate to measure service latency.")
    parser.add_argument("--logon-mode", choices=["scram", "proprietary"], default="scram",
                        help="Authentication mode for fix8 clients.  'scram' (default): "
                             "standard SCRAM-SHA-256 with an empty password (fix8 sends no "
                             "tag 554).  'proprietary': skip SCRAM credential rewrite, used "
                             "when testing on RHEL8 with the proprietary logon path.")
    parser.add_argument("--allow-untuned-machine", action="store_true",
                        help="run even though this machine's processor settings make latency figures meaningless. "
                             "For a run wanted for something other than latency")
    parser.add_argument("--keep-state", action="store_true",
                        help="start on the write-ahead logs, open-order regions and lease records earlier runs left, instead "
                             "of clearing them first. Only for a run that means to measure a restart on that state")

    parser.add_argument("--client-cpus", default="",
                        help="the CPUs to run the load client on, as taskset -c takes them, for example 0,1. Every latency "
                             "comparison pins the client, so that it does not land on the venue's cores")

    args = parser.parse_args()
    if args.client_cpus:
        log(f"  the load client runs on CPUs {args.client_cpus}")
    check_load_arguments(parser, args)
    if args.profile and args.capture:
        parser.error("--capture is FIX wire capture; a profile run drives the binary gateway")

    # A profile run drives binary_load_client against the binary gateway unconditionally --
    # run_trading_day() asks for the binary listen port and nothing consults --gateway on the
    # way there. Everything *else* keyed off --gateway therefore has to be told, or it
    # configures the run for a client that never logs on: credentials are provisioned for
    # f8test's comp id while binary_load_client logs on as LOADCLIENT and is refused, perf
    # attaches to the idle FIX gateway, and the post-shutdown ground-truth check takes the
    # wrong branch. That combination cost a run: every phase exited 1 in zero seconds with
    # "logon refused (AuthenticationFailed)", which reads like a broken venue rather than a
    # flag that was never passed. The coupling is a fact about the harness, so state it here
    # rather than making each caller remember it.
    if args.profile and args.gateway != "binary":
        args.gateway = "binary"

    # Refuse a run this machine cannot measure honestly.
    #
    # A trading-day run takes nearly two hours, and its whole purpose is the numbers at the end.
    # With the processor settings left at their defaults those numbers are wrong by a factor of
    # five to seven, and nothing about the run says so: it completes, the report renders, and the
    # figures are simply untrue. That has already happened once on this project, in September,
    # when it turned out every latency figure taken until then had been distorted that way.
    #
    # Refused rather than warned, because a warning printed at the start of a two-hour run is a
    # warning nobody is present to read. --allow-untuned-machine is there for the case where the
    # run is wanted for something other than latency.
    ready, machine_problems = measurement_machine.describe_state()
    if not ready and not args.allow_untuned_machine:
        print("This machine is not in a state where a latency measurement would mean anything:")
        for problem in machine_problems:
            print(f"  - {problem}")
        print()
        print("Put it right with:  sudo python3 scripts/measurement_machine.py --on")
        print("Or run anyway with: --allow-untuned-machine")
        sys.exit(1)
    if not ready:
        print("WARNING: running on a machine whose latency figures will be wrong by several times, because")
        print("         --allow-untuned-machine was given. Do not compare these numbers with any others.")

    prefix     = resolve_prefix(args.prefix)
    bin_dir    = prefix / "bin"
    etc_dir    = prefix / "etc"
    log_dir    = prefix / "log"
    perf_dir   = prefix / "perf" / datetime.now().strftime("%Y%m%d_%H%M%S")
    gateway_under_test = gateway_component(args.gateway, args.gateway_instance)
    gateway_metrics_port = component_metrics_port(prefix, f"{'binary' if args.gateway == 'binary' else 'fix'}_order_gateway", gateway_under_test)

    gw_config = prefix / "etc" / "fix_order_gateway" / f"fix_order_gateway_{args.gateway_instance}.toml"

    preflight(prefix, fix_client=args.fix_client)
    if args.profile:
        check_profile_fits_the_record_of_commands(prefix, Path(args.profile), args.clients)
    # Every run starts from nothing an earlier run left; see devenv.clear_state_for_a_run.
    if args.keep_state:
        log("  --keep-state: starting on the WALs, open-order regions and lease records earlier runs left")
    else:
        devenv.clear_state_for_a_run(prefix)

    # A performance figure measured against a venue built before the current edits is a figure
    # about the older code, and the report would not say so. This is the run where that matters
    # most: a number gets quoted long after the run that produced it. See BUG-0015.
    deployment_freshness.report(prefix, say=log)

    log_dir.mkdir(parents=True, exist_ok=True)
    perf_dir.mkdir(parents=True, exist_ok=True)

    if args.capture:
        if not gw_config.is_file():
            die(f"fix_order_gateway config not found: {gw_config}")
        set_fix_capture_enabled(gw_config, True)
        log("FIX capture enabled in fix_order_gateway config")

    use_installed_libraries(prefix)

    log("=== perf_run ===")
    log(f"  install prefix : {prefix}")
    log(f"  perf output    : {perf_dir}")
    cg_desc = f"{CALLGRAPH},{DWARF_STACK_SIZE}" if CALLGRAPH == "dwarf" else CALLGRAPH
    targets_desc = ("the matching engine and the sequencer that lead, and "
                    + gateway_component(args.gateway, args.gateway_instance))
    log(f"  call-graph     : {cg_desc}  (freq={FREQ} Hz, mmap={PERF_MMAP_SIZE})")
    log(f"  perf targets   : {targets_desc}")
    log(f"  gateway        : {args.gateway}"
        f"{'  (implied by --profile)' if args.profile else ''}")
    log(f"  clients        : {args.clients}")
    log(f"  burst          : {args.burst}  ({args.clients * args.burst * 1000} orders total)")
    log(f"  FIX capture    : {'enabled' if args.capture else 'disabled'}")
    log(f"  logon mode     : {args.logon_mode}, FIX client {args.fix_client}")

    creds_file = export_credentials(etc_dir)
    if args.profile:
        check_profile_fits_the_load_firms_share(prefix, Path(args.profile), args.clients)
    if args.gateway == "binary":
        ensure_binary_load_credentials(creds_file, args.clients)
    else:
        ensure_fix8_credentials(creds_file, fix8_comp_ids(args.clients), fix_load_password(args.fix_client), args.logon_mode)

    # -- launch applications in dependency order (mirrors dev.toml startup_order)
    stop_resource_monitor = None
    # Read from the gateway before it is shut down; None if they could not be read.
    gateway_counts = None
    profile_manifest: list = []

    # Each tuple: (name, binary, config, optional_workdir).
    # auth services must start first; gateway connects to them on startup.
    steps = [
        ("auth_service_a", "authentication_service",
         etc_dir / "authentication_service" / "authentication_service_a.toml",
         etc_dir / "authentication_service"),
        ("auth_service_b", "authentication_service", etc_dir / "authentication_service" / "authentication_service_b.toml", etc_dir / "authentication_service"),
        ("witness",                "witness",                etc_dir / "witness"               / "witness.toml",                  None),
        ("arbiter_primary",        "arbiter",                etc_dir / "arbiter"               / "arbiter_primary.toml",                  None),
        ("arbiter_secondary",      "arbiter",                etc_dir / "arbiter"               / "arbiter_secondary.toml",        None),
        ("matching_engine_primary", "matching_engine",       etc_dir / "matching_engine"       / "matching_engine_primary.toml",  None),
        ("matching_engine_secondary", "matching_engine",    etc_dir / "matching_engine"       / "matching_engine_secondary.toml",None),
        ("sequencer_primary",      "sequencer",              etc_dir / "sequencer"             / "sequencer_primary.toml",        etc_dir / "sequencer"),
        ("sequencer_secondary",    "sequencer",              etc_dir / "sequencer"             / "sequencer_secondary.toml",      etc_dir / "sequencer"),
        ("fix_order_gateway_a", "fix_order_gateway",
         etc_dir / "fix_order_gateway" / "fix_order_gateway_a.toml", etc_dir / "fix_order_gateway"),
        ("fix_order_gateway_b", "fix_order_gateway",
         etc_dir / "fix_order_gateway" / "fix_order_gateway_b.toml", etc_dir / "fix_order_gateway"),
        ("binary_order_gateway_a", "binary_order_gateway",
         etc_dir / "binary_order_gateway" / "binary_order_gateway_a.toml",
         etc_dir / "binary_order_gateway"),
        ("binary_order_gateway_b", "binary_order_gateway",
         etc_dir / "binary_order_gateway" / "binary_order_gateway_b.toml",
         etc_dir / "binary_order_gateway"),
    ]

    # Every gateway instance of both protocols runs whichever one is under test, so the
    # process set -- and therefore the machine's load -- is the same in every run and the
    # results are comparable. The idle ones do nothing but hold their listeners open.
    # The sequencer is here because on 2026-08-31 it was the process that stalled, and it was
    # the one process not being profiled. A run recording the matching engine and the gateway
    # produced a report about two components that were not the problem: the p99 tail was a
    # sequencer reactor stall, growing from 91 ms to 407 ms over an hour, and the perf data
    # that would have said why had not been collected. A profile that omits a component on the
    # order path cannot be read as evidence about that component -- only about the ones it
    # watched. Which sequencer and which matching engine lead is known only once they have said so, so the set is
    # completed then: profiling an instance that follows records a process doing almost nothing.
    perf_targets = {gateway_under_test}

    # The components say which instance of each pair leads, and when the gateway is connected, as test events.
    listener = venue_events.start_listener(prefix)

    app_procs:  list[tuple[str, subprocess.Popen]] = []
    perf_procs: list[tuple[str, subprocess.Popen]] = []

    def full_shutdown() -> None:
        shutdown_processes(app_procs)
        stop_perf_procs(perf_procs)
        if app_procs:
            generate_reports([n for n, _ in app_procs], perf_dir)

    try:
        for name, bin_name, config, workdir in steps:
            if not config.is_file():
                die(f"config not found: {config}")
            proc = launch_app(name, bin_name, venue_events.with_test_events(config, listener, name), bin_dir, log_dir, workdir=workdir)
            app_procs.append((name, proc))
            venue_events.keep_reading(listener, STARTUP_DELAY)

        leaders = start_trading_once_ready(prefix, app_procs, listener, gateway_under_test, READY_TIMEOUT)
        perf_targets |= {leaders.sequencer, leaders.matching_engine}
        me_metrics_port = component_metrics_port(prefix, "matching_engine", leaders.matching_engine)

        # Start sampling memory before any load is offered, so the baseline is recorded.
        stop_resource_monitor = start_resource_monitor(app_procs, perf_dir)

        # Attach perf to targeted processes
        log("=== Attaching perf to all processes ===")
        for name, proc in app_procs:
            if name in perf_targets:
                perf_proc = attach_perf(name, proc.pid, perf_dir)
                perf_procs.append((name, perf_proc))
        time.sleep(1)  # give perf a moment to start recording

        # Drive load through whichever gateway is under test.
        load_started = time.time()
        if args.profile:
            profile_manifest = run_trading_day(bin_dir, perf_dir, Path(args.profile), args.clients,
                                               gateway_listen_port(prefix, "binary", args.gateway_instance), client_cpus=args.client_cpus)
        elif args.gateway == "binary":
            run_binary_load_session(bin_dir, perf_dir, args.burst, args.clients, args.rate,
                                    port=gateway_listen_port(prefix, "binary", args.gateway_instance), client_cpus=args.client_cpus)
        else:
            run_fix_load(args.fix_client, FixLoad(me_metrics_port, gateway_metrics_port, args.burst, log_dir if args.client_logs else None,
                                                  listener, args.client_cpus), prefix, args.gateway_instance, args.clients)

        log(f"Waiting {POST_ORDER_WAIT:.0f}s for pipeline to drain ...")
        venue_events.keep_reading(listener, POST_ORDER_WAIT)
        load_ended = time.time()

        # Read the ME's accepted-order counter BEFORE shutting anything down. The counter
        # lives in the process, so unlike a Quill log it does not survive SIGTERM. Taken after
        # the drain wait so it counts
        # everything the pipeline had in flight.
        me_accepted_total = read_counter(me_metrics_port, "orders_processed_total")
        me_refused_full_book = read_counter(me_metrics_port, "orders_refused_full_book_total")
        # The gateway's counters likewise, for the same reason.
        gateway_counts = read_gateway_counters(gateway_metrics_port)

        full_shutdown()
        draw_round_trip(gateway_under_test, load_started, load_ended, perf_dir)

    except KeyboardInterrupt:
        log("Interrupted — shutting down cleanly ...")
        full_shutdown()
        if args.capture:
            set_fix_capture_enabled(gw_config, False)
        sys.exit(130)
    except BaseException:
        # Covers die() → sys.exit(), broken-pipe errors, and any other
        # unexpected exception.  Always clean up running processes so that
        # a failed run does not leave orphaned binaries behind.
        log("Failure — shutting down all running processes ...")
        shutdown_processes(app_procs)
        stop_perf_procs(perf_procs)
        raise
    finally:
        # Stopped here rather than beside the shutdown calls: the failure path does not run
        # full_shutdown(), and the whole point of this file is that it survives the crash it
        # exists to explain.
        if stop_resource_monitor is not None:
            stop_resource_monitor()
        listener.close()

        if args.capture:
            set_fix_capture_enabled(gw_config, False)
            log("FIX capture disabled in fix_order_gateway config")

    # Post-shutdown ground-truth counts.  Read after all processes have exited so
    # any in-flight log entries are flushed.  GW-ER-SENT is the authoritative
    # end-to-end signal: it confirms the full NOS→ME→sequencer→gateway→fix8 path.
    # A profile offers what its phases offered, not clients x burst x 1000 -- that
    # arithmetic belongs to a flat run and reported a phantom mismatch against a profile.
    # Cancels are excluded deliberately: this figure is checked against the matching
    # engine's accepted-ORDER count, and a cancel removes an order rather than adding one.
    if profile_manifest:
        total_orders = sum(entry["orders_offered"] for entry in profile_manifest)
    else:
        total_orders = args.clients * args.burst * 1000
    # From the counter captured before shutdown, not from the log: the per-order line is
    # Debug now. None means the endpoint could not be read, which is a different failure
    # from "accepted nothing" and must not be reported as a count of zero.
    me_final = -1 if me_accepted_total is None else int(me_accepted_total)
    # An order refused because the open-order region is full has been answered. trading_day.toml fills the region on purpose.
    if me_final >= 0:
        refused_full_book = int(me_refused_full_book or 0)
        if refused_full_book:
            log(f"  {refused_full_book:,} order(s) were refused because the matching engine's open-order region is full, and count as answered")
        me_final += refused_full_book

    if args.gateway == "binary":
        # The binary gateway logs no line per execution report, deliberately: doing so
        # would import the FIX gateway's per-ER logging cost into the measurement meant to
        # compare the two. binary_load_client counted its own sends and receipts and has
        # already failed the run if they did not match, so the ME count is the only
        # independent check worth making here.
        log("=== Post-shutdown ground-truth counts ===")
        # "I could not measure this" and "this measurement came out wrong" are different
        # results, and only the second is about the venue. Reporting the first as the second
        # sends the reader to look for a fault in the system rather than in the instrument,
        # which is the more expensive mistake and the one this check exists to prevent being
        # made: it was itself built after a false report of 166 lost orders cost a day, and
        # every one of that million turned out to be present.
        if me_final < 0:
            log("  ME-ORD        : COULD NOT READ the matching engine's metrics endpoint.")
            log("                  Is metrics_enabled true for this environment?")
            log("  ER delivery   : verified by binary_load_client (it exits non-zero on any shortfall)")
            log("=== NOT VERIFIED — the run completed, but its order count could not be read ===")
            log("    This is not a failure of the venue. Nothing here says an order was lost;")
            log("    it says the check could not be carried out. Fix the endpoint and re-run")
            log("    to find out either way.")
            log("=== Done ===")
            sys.exit(2)
        log(f"  ME-ORD        : {me_final:>10,} / {total_orders:,}  "
            f"{'OK' if me_final == total_orders else 'MISMATCH'}")
        log("  ER delivery   : verified by binary_load_client (it exits non-zero on any shortfall)")
        if me_final != total_orders:
            log("=== FAIL — the matching engine did not accept every order ===")
            sys.exit(1)
        log("=== PASS — all orders processed ===")
        log("=== Done ===")
        return

    # From the gateway's counters, read before it was shut down. Unread is reported as such, not as zero: the
    # endpoint not answering says nothing about whether any order was lost.
    if gateway_counts is None:
        log("=== Post-shutdown ground-truth counts ===")
        log(f"  The gateway's counters could not be read on port {gateway_metrics_port}, so whether every order was answered "
            "is not known. Is metrics_enabled true for this environment?")
        log("=== NOT VERIFIED ===")
        sys.exit(2)
    gw_er_sent = gateway_counts["sent"]
    gw_er_dropped = gateway_counts["dropped"]
    gw_nos_recv = gateway_counts["received"]
    nos_ok        = gw_nos_recv == total_orders
    # Every order generates an ER; the gateway either delivers it (GW-ER-SENT) or
    # drops it because the client already disconnected. "short" (fewer accounted
    # for than orders) is a real pipeline loss; a low delivered-count alone is
    # not, since dropped ERs are expected when clients leave mid-stream.
    er_accounted  = gw_er_sent + gw_er_dropped
    er_short      = er_accounted < total_orders
    er_excess     = er_accounted > total_orders

    log("=== Post-shutdown ground-truth counts ===")
    # Not counted, rather than counted as -1. Feeding the sentinel to count_status prints
    # "SHORT by 1,000,001", which reads as the venue having lost everything it was sent.
    if me_final < 0:
        log(f"  ME-ORD        :  NOT READ  / {total_orders:,}  (metrics endpoint unavailable; "
            f"this line says nothing about whether orders were lost)")
    else:
        log(f"  ME-ORD        : {me_final:>10,} / {total_orders:,}  {count_status(me_final, total_orders)}")
    log_gateway_answers(gateway_counts, total_orders)

    # PASS: the gateway received every NOS and every ER was accounted for --
    # delivered, or dropped because its client had already disconnected. ERs that
    # are neither (er_short) are genuinely lost in the sequencer->gateway pipeline.
    if nos_ok and not er_short:
        if gw_er_dropped > 0:
            log(f"=== PASS — all orders processed; {gw_er_sent:,} ERs delivered, "
                f"{gw_er_dropped:,} dropped for disconnected clients ===")
        elif er_excess:
            log(f"=== PASS — all orders processed; {er_accounted - total_orders:,} extra ERs "
                f"(partial fills or HA double-forwarding) ===")
        else:
            log("=== PASS — all orders processed and every ER delivered ===")
    elif not nos_ok:
        # Checked BEFORE er_short, and the order matters. When the gateway never received
        # the orders it is the primary fact, and the missing ERs are its consequence, not a
        # second independent fault. Reporting the ER shortfall first blamed the venue for a
        # load generator that had not sent -- a false alarm about pipeline data loss that
        # cost real time to chase down.
        missing = total_orders - gw_nos_recv
        log(f"=== FAIL — {missing:,} NOS never reached the gateway "
            f"(load generator sent fewer than requested; the venue is not implicated) ===")
        if er_accounted == gw_nos_recv:
            log(f"           the venue produced an ER for every one of the {gw_nos_recv:,} "
                f"orders it did receive")
    elif er_short:
        log(f"=== FAIL — {total_orders - er_accounted:,} ERs unaccounted for "
            f"(every NOS reached the gateway, so these were lost in the "
            f"sequencer→gateway pipeline) ===")
    else:
        log(f"=== FAIL — unexpected state: "
            f"ME-ORD={me_final:,} NOS={gw_nos_recv:,} ER={gw_er_sent:,} ===")

    log("=== Done ===")
    # A failed run exits non-zero, as the binary gateway's does above: release_check.py runs this script as a release
    # gate and reads only its exit status, so a run that reported FAIL and exited 0 would pass the gate.
    if not (nos_ok and not er_short):
        sys.exit(1)


if __name__ == "__main__":
    main()
