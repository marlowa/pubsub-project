#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
callgrind_run.py — start the full FIX sequencer system under valgrind callgrind,
                   fire NOS orders via fix8, then SIGTERM the profiled processes
                   so callgrind flushes one profile per process.

This is the callgrind counterpart of perf_run.py, but it is NOT a drop-in copy:
perf samples an already-running native process, whereas callgrind runs the guest
in an instrumentation VM (~20-50x slower) from launch to exit.  Two consequences
shape this script:

  * Readiness is established by POLLING component logs (leader election, gateway
    operational, FIX logon) rather than by fixed sleeps -- polling self-adjusts
    to the slowdown.  See the readiness markers and READY_TIMEOUT/LOGON_TIMEOUT.
  * There are no flamegraphs.  Flamegraphs come from stack SAMPLES (perf's model);
    callgrind produces an exact weighted call graph.  Visualise it in kcachegrind
    (or qcachegrind); the text report is produced with callgrind_annotate.

Usage (from the project root):
    ./callgrind_run.py                         # 1 client, 1 burst
    ./callgrind_run.py --burst=5               # 1 client, 5 x T = 5000 orders
    ./callgrind_run.py --clients=3             # 3 concurrent clients, 1 burst each
    ./callgrind_run.py --burst=4 --clients=2   # 2 clients x 4 bursts = 8000 orders
    ./callgrind_run.py installed --burst=2     # explicit install prefix

Options:
    --burst=N     Number of times the 'T' command is sent per fix8 session.
                  Each 'T' sends 1000 NOS messages.  Default: 1.
    --clients=N   Number of concurrent fix8 sessions.  All sessions start
                  simultaneously and each sends --burst T commands.  Default: 1.

Output directory:
    <prefix>/callgrind/<YYYYMMDD_HHMMSS>/
        <name>.callgrind.out.<pid>   raw callgrind profile (open in kcachegrind)
        <name>.callgrind.stderr      valgrind stderr log (for sanity checking)
        report.txt                   combined callgrind_annotate text report

Visualise:
    kcachegrind <prefix>/callgrind/<ts>/fix_order_gateway.callgrind.out.<pid>
"""

from __future__ import annotations
import argparse
import re
import signal
import subprocess
import sys
from datetime import datetime
from pathlib import Path

# How many orders the matching engine accepted is read from its own counter, orders_processed_total, as
# perf_run.py reads it, and not from its Quill log: the line it logs for each accepted order is at Debug.
# What the gateway took and answered is read from its counters likewise, and which instance of each pair leads from
# the components' test events.
import devenv
import venue_events
from perf_run import (FIX8_PASSWORD, TRADING_DAY, add_load_arguments, check_load_arguments, component_metrics_port, count_status, die,
                      ensure_binary_load_credentials, ensure_fix8_credentials, export_credentials, fix8_comp_ids, fix8_config_for_client,
                      gateway_listen_port, log, log_gateway_answers, preflight, read_counter, read_gateway_counters, resolve_prefix,
                      run_binary_load_session, run_fix8_session, set_fix_capture_enabled, start_trading_once_ready, use_installed_libraries)

# ── tunables ──────────────────────────────────────────────────────────────────
# Callgrind runs the guest inside an instrumentation VM, typically 20-50x slower
# than native.  Unlike perf -- which samples an already-running native process --
# every component we profile is slow from launch through shutdown.  So readiness
# is established by waiting for the components' test events (which self-adjusts to the slowdown)
# rather than by fixed sleeps tuned for native speed.
STARTUP_DELAY     = 1.0   # seconds between app launches (staggering only)
POST_ORDER_WAIT   = 2.0   # seconds after last order before SIGTERM

# Generous, callgrind-scaled upper bounds (wall-clock).  Waiting returns as soon
# as the event arrives, so these are ceilings, not fixed delays.
READY_TIMEOUT = 600.0     # leader election + gateway connected under callgrind
LOGON_TIMEOUT = 300.0     # FIX SCRAM logon round-trip through the slowed gateway
ORDER_TIMEOUT = 1800.0    # order/ER completion for a burst through slowed components

# Callgrind only writes its profile when the guest exits CLEANLY.  A SIGKILL'd
# valgrind writes nothing, so give it a long window to shut down and flush.
CALLGRIND_FLUSH_TIMEOUT = 600.0  # seconds to wait for clean exit + profile dump

# HA/session timeout fields to relax for a profiling run.  Under callgrind the
# profiled components run ~20-50x slower, so wall-clock timeouts that are fine at
# native speed will trip -- e.g. a slowed leader failing to renew its lease in time
# and losing it, or the profiled gateway aborting its own FIX logon before the (also
# slowed) SCRAM round-trip completes.  Values appear either as bare ints
# ("catch_up_retry_seconds = 15") or quoted durations ("logon_timeout = \"30s\"");
# both are handled, preserving any unit suffix.
#
# The three lease values are scaled together, and in every configuration that has
# them, including components that are not being profiled. Every voter must use the
# same lease period -- a voter that took the lease to be shorter than the instance
# holding it would promise its vote elsewhere while the holder still relied on it --
# and scaling all three by one factor keeps the ratios the configuration check requires.
_TIMEOUT_KEYS = (
    "period_milliseconds",
    "drift_allowance_milliseconds",
    "renewal_interval_milliseconds",
    "catch_up_retry_seconds",
    "logon_timeout",
    "scram_auth_timeout",
)


def _scale_timeout_text(text: str, factor: int) -> str:
    def repl(match: "re.Match") -> str:
        prefix, open_quote, number, unit, close_quote = match.groups()
        return f"{prefix}{open_quote or ''}{int(number) * factor}{unit}{close_quote or ''}"

    for key in _TIMEOUT_KEYS:
        pattern = re.compile(rf'(?m)^(\s*{re.escape(key)}\s*=\s*)(")?(\d+)(\w*)(")?\s*$')
        text = pattern.sub(repl, text)
    return text


def relax_timeouts(config_paths: list[Path], factor: int,
                   originals: dict[Path, str]) -> None:
    """Scale every timeout field in each config by `factor`.

    The original text of each touched file is recorded in `originals` (a caller-
    owned dict) BEFORE it is rewritten, so restore_configs() can revert the exact
    pre-run configs even if this aborts part-way through.
    """
    for path in config_paths:
        if not path.is_file():
            continue
        original = path.read_text()
        originals[path] = original
        scaled = _scale_timeout_text(original, factor)
        if scaled != original:
            path.write_text(scaled)


def restore_configs(originals: dict[Path, str]) -> None:
    """Writes each configuration back as it was before the run changed it, warning of any that cannot be written."""
    for path, text in originals.items():
        try:
            path.write_text(text)
        except OSError as exc:
            log(f"  WARNING: could not restore {path.name}: {exc}")


def launch_app_under_callgrind(name: str, bin_name: str, config: Path,
                               bin_dir: Path, log_dir: Path,
                               *, callgrind_dir: Path,
                               workdir: Path | None = None) -> subprocess.Popen:
    """Starts the component @p name under valgrind's callgrind, writing its profile into @p callgrind_dir, and returns its
    process; stops the run if its configuration is missing."""
    if not config.is_file():
        die(f"config not found: {config}")

    log_file = log_dir / f"{name}.log"
    stderr_file = callgrind_dir / f"{name}.callgrind.stderr"
    output_file_template = str(callgrind_dir / f"{name}.callgrind.out.%p")

    log(f"Starting {name} under Valgrind Callgrind...")
    cwd = str(workdir) if workdir is not None else str(log_dir)

    # --separate-threads=yes: this is a multithreaded reactor; without it every
    #   thread is merged into one profile, burying the per-thread costs we care
    #   about (e.g. reactor-thread control-command handling).
    # (--num-callers is a valgrind-core/memcheck option; it does nothing useful
    #  for callgrind, which records the full call graph regardless.)
    valgrind_cmd = [
        "valgrind",
        "--tool=callgrind",
        "--separate-threads=yes",
        f"--callgrind-out-file={output_file_template}",
    ]

    app_cmd = [str(bin_dir / bin_name), str(log_file), str(config)] + ["--trading-day", str(TRADING_DAY)]
    full_cmd = valgrind_cmd + app_cmd

    with open(stderr_file, "w", encoding="utf-8") as stderr_fh, open(
        log_dir / f"{name}.stdout", "w", encoding="utf-8"
    ) as stdout_fh:
        # Not in a with block: it outlives this function. The component, under Callgrind, which runs until shutdown_processes stops it.
        # pylint: disable-next=consider-using-with
        proc = subprocess.Popen(
            full_cmd,
            cwd=cwd,
            stdout=stdout_fh,
            stderr=stderr_fh,
        )
    log(f"  {name} running under Callgrind (PID {proc.pid})")
    return proc


def shutdown_processes(named_procs: list[tuple[str, subprocess.Popen]]) -> None:
    """Sends SIGTERM to each component, which makes callgrind write its profile, and waits for each to exit, killing one
    that does not."""
    log("Sending SIGTERM (signal 15) to applications to trigger Callgrind dumps...")
    for name, proc in named_procs:
        if proc.poll() is None:
            try:
                proc.send_signal(signal.SIGTERM)
            except ProcessLookupError:
                # It exited between the poll and the signal, so there is nothing to tell.
                pass

    for name, proc in named_procs:
        try:
            proc.wait(timeout=CALLGRIND_FLUSH_TIMEOUT)
            log(f"  {name} exited cleanly (Callgrind profile flushed)")
        except subprocess.TimeoutExpired:
            # A SIGKILL'd valgrind writes NO profile, so this loses the data for
            # this process. Only do it as a last resort to avoid hanging forever.
            log(f"  WARNING: {name} did not exit within {CALLGRIND_FLUSH_TIMEOUT:.0f}s after "
                f"SIGTERM — sending SIGKILL. Its Callgrind profile will be LOST; raise "
                f"CALLGRIND_FLUSH_TIMEOUT if this recurs.")
            proc.kill()
            proc.wait()


def generate_reports(app_names: list[str], callgrind_dir: Path) -> None:
    """Writes report.txt in @p callgrind_dir, with callgrind_annotate's summary of each component's profile."""
    report_path = callgrind_dir / "report.txt"
    log(f"Generating callgrind reports → {callgrind_dir}")

    with open(report_path, "w", encoding="utf-8") as report_fh:
        for name in app_names:
            # With --separate-threads=yes, callgrind writes each thread's profile to a file of its own, ending -01, -02 and
            # so on, and leaves the file named for the process empty; callgrind_annotate cannot read an empty file.
            data_files = sorted(path for path in callgrind_dir.glob(f"{name}.callgrind.out.*") if path.stat().st_size > 0)
            if not data_files:
                log(f"  WARNING: no callgrind data found for {name} — skipping")
                continue

            for data in data_files:
                header = (
                    f"{'=' * 70}\n"
                    f"  {name} ({data.name})\n"
                    f"{'=' * 70}\n"
                )
                print(header, end="")
                report_fh.write(header)

                result = subprocess.run(
                    ["callgrind_annotate", "--auto=yes", str(data)],
                    capture_output=True, text=True, check=False,
                )
                if result.returncode != 0:
                    die(
                        f"callgrind_annotate failed for {data} with exit code {result.returncode}:\n"
                        f"{result.stderr.strip()}"
                    )

                print(result.stdout)
                report_fh.write(result.stdout + "\n")

    log(f"Combined text report : {report_path}")


def wait_for_the_profiled_engine_to_lead(app_procs: list[tuple[str, subprocess.Popen]], listener) -> None:
    """Waits up to READY_TIMEOUT seconds for matching_engine_primary, the profiled engine, to lead; stops the run if it
    does not, or if a component in @p app_procs has already stopped.

    Every component started so far must still be running: one that stopped at launch, such as a sequencer that could not
    read its certificates, would otherwise be found only when the wait runs out.
    """
    for started, process in app_procs:
        if process.poll() is not None:
            die(f"{started} (PID {process.pid}) died during startup (exit code {process.returncode})")
    log(f"Waiting until matching_engine_primary leads before starting matching_engine_secondary (up to {READY_TIMEOUT:.0f}s) ...")
    if venue_events.wait_for_leader(listener, ("matching_engine_primary",), READY_TIMEOUT) is None:
        die(f"matching_engine_primary, the profiled matching engine, did not lead within {READY_TIMEOUT:.0f}s")
    log("  matching_engine_primary leads")


def main() -> None:
    """Starts the venue with each component under callgrind, sends it FIX orders, stops it so that callgrind writes its
    profiles, writes the reports, and puts back every configuration it changed."""
    parser = argparse.ArgumentParser(description=__doc__,
                                       formatter_class=argparse.RawDescriptionHelpFormatter)
    add_load_arguments(parser)
    parser.add_argument("--rate", type=int, default=0, metavar="N",
                        help="Orders per second per session (binary gateway only).  Rarely "
                             "needed here: under callgrind the profiler is the constraint.")
    parser.add_argument("--logon-mode", choices=["scram", "proprietary"], default="scram",
                        help="Authentication mode for fix8 clients.")
    parser.add_argument("--slowdown-factor", type=int, default=50, metavar="N",
                        help="Multiply HA/session timeouts by N for the run so callgrind's "
                             "~20-50x slowdown does not trip failover or FIX logon timeouts. "
                             "Restored afterwards. Default: 50. Use 1 to leave configs untouched.")
    parser.add_argument("--keep-state", action="store_true",
                        help="start on the write-ahead logs, open-order regions and lease records earlier runs left, instead "
                             "of clearing them first. Only for a run that means to measure a restart on that state")
    args = parser.parse_args()
    check_load_arguments(parser, args)
    if args.slowdown_factor < 1:
        parser.error("--slowdown-factor must be >= 1")

    prefix     = resolve_prefix(args.prefix)
    bin_dir    = prefix / "bin"
    etc_dir    = prefix / "etc"
    log_dir    = prefix / "log"
    callgrind_dir = prefix / "callgrind" / datetime.now().strftime("%Y%m%d_%H%M%S")
    me_metrics_port = component_metrics_port(prefix, "matching_engine", "matching_engine_primary")
    # Read once the orders have drained and before the venue is shut down: a stopped engine has no
    # metrics endpoint to read.
    me_accepted = None
    # The gateway's counters, read likewise before it is shut down; None if they could not be read.
    gateway_counts = None

    gw_config = prefix / "etc" / "fix_order_gateway" / "fix_order_gateway_a.toml"

    # Launched components whose HA/session timeouts must be relaxed so callgrind's
    # slowdown does not trip failover or the gateway's own FIX logon timeout.
    timeout_configs = [
        etc_dir / "witness" / "witness.toml",
        etc_dir / "arbiter" / "arbiter_primary.toml",
        etc_dir / "arbiter" / "arbiter_secondary.toml",
        etc_dir / "matching_engine" / "matching_engine_primary.toml",
        etc_dir / "matching_engine" / "matching_engine_secondary.toml",
        etc_dir / "matching_engine_publisher" / "matching_engine_publisher_primary.toml",
        etc_dir / "matching_engine_publisher" / "matching_engine_publisher_secondary.toml",
        etc_dir / "sequencer" / "sequencer_primary.toml",
        etc_dir / "sequencer" / "sequencer_secondary.toml",
        gw_config,  # logon_timeout / scram_auth_timeout
    ]

    preflight(prefix, "valgrind")
    log_dir.mkdir(parents=True, exist_ok=True)
    # Every run starts from nothing an earlier run left; see devenv.clear_state_for_a_run.
    if args.keep_state:
        log("  --keep-state: starting on the WALs, open-order regions and lease records earlier runs left")
    else:
        devenv.clear_state_for_a_run(prefix)
    callgrind_dir.mkdir(parents=True, exist_ok=True)

    if args.capture and not gw_config.is_file():
        die(f"fix_order_gateway config not found: {gw_config}")

    use_installed_libraries(prefix)

    log("=== callgrind_run ===")
    log(f"  install prefix : {prefix}")
    log(f"  callgrind output: {callgrind_dir}")
    targets_desc = ("matching_engine_primary, "
                    + ("binary_order_gateway_a" if args.gateway == "binary" else "fix_order_gateway_a"))
    log("  valgrind tool  : callgrind")
    log(f"  callgrind targets: {targets_desc}")
    log(f"  gateway        : {args.gateway}")
    log(f"  clients        : {args.clients}")
    log(f"  burst          : {args.burst}  ({args.clients * args.burst * 1000} orders total)")
    log(f"  FIX capture    : {'enabled' if args.capture else 'disabled'}")
    log(f"  logon mode     : {args.logon_mode}")
    log(f"  timeout scale  : x{args.slowdown_factor}")

    creds_file = export_credentials(etc_dir)
    if args.gateway == "binary":
        ensure_binary_load_credentials(creds_file, args.clients)
    else:
        ensure_fix8_credentials(creds_file, fix8_comp_ids(args.clients), FIX8_PASSWORD, args.logon_mode)

    steps = [
        ("auth_service_a", "authentication_service",
         etc_dir / "authentication_service" / "authentication_service_a.toml", etc_dir / "authentication_service"),
        ("auth_service_b", "authentication_service", etc_dir / "authentication_service" / "authentication_service_b.toml", etc_dir / "authentication_service"),
        ("witness",            "witness",                etc_dir / "witness"                / "witness.toml",                None),
        ("arbiter_primary",        "arbiter",                etc_dir / "arbiter"                / "arbiter_primary.toml",        None),
        ("arbiter_secondary",      "arbiter",                etc_dir / "arbiter"                / "arbiter_secondary.toml",      None),
        ("matching_engine_primary", "matching_engine",        etc_dir / "matching_engine"        / "matching_engine_primary.toml", None),
        # Started in etc/sequencer, as perf_run.py starts them: a sequencer finds its operator listener's certificates
        # relative to the directory it is started in, and stops at once if they are not there.
        ("sequencer_primary",      "sequencer",              etc_dir / "sequencer"              / "sequencer_primary.toml",      etc_dir / "sequencer"),
        ("sequencer_secondary",    "sequencer",              etc_dir / "sequencer"              / "sequencer_secondary.toml",    etc_dir / "sequencer"),
        # After the sequencers, and started only once the profiled engine leads: see the loop below.
        ("matching_engine_secondary", "matching_engine",      etc_dir / "matching_engine"        / "matching_engine_secondary.toml",None),
        ("fix_order_gateway_a", "fix_order_gateway",
         etc_dir / "fix_order_gateway" / "fix_order_gateway_a.toml", etc_dir / "fix_order_gateway"),
        ("binary_order_gateway_a", "binary_order_gateway",
         etc_dir / "binary_order_gateway" / "binary_order_gateway_a.toml", etc_dir / "binary_order_gateway"),
    ]

    # Both gateways run whichever is under the profiler, so the process set is the same in
    # either run and the two are comparable. Only the one under test is profiled: callgrind
    # slows its target by one to two orders of magnitude, so profiling the idle one would
    # cost the run dearly for nothing.
    callgrind_targets = {"matching_engine_primary"}
    callgrind_targets.add("binary_order_gateway_a" if args.gateway == "binary" else "fix_order_gateway_a")

    # Readiness is judged on whichever gateway is under the profiler: it is the slow one to
    # come up, and the unprofiled one says nothing about the run being ready.
    gateway_under_test = "binary_order_gateway_a" if args.gateway == "binary" else "fix_order_gateway_a"
    gateway_metrics_port = component_metrics_port(prefix, "binary_order_gateway" if args.gateway == "binary" else "fix_order_gateway",
                                                  gateway_under_test)

    # The components say which instance of each pair leads, and when the gateway is connected, as test events.
    listener = venue_events.start_listener(prefix)

    app_procs: list[tuple[str, subprocess.Popen]] = []

    # Populated by relax_timeouts() inside the try; reverted in the finally so the
    # configs are always restored, even on early failure.
    original_configs: dict[Path, str] = {}

    def full_shutdown() -> None:
        shutdown_processes(app_procs)
        # Only the profiled processes produce callgrind output; reporting the
        # unprofiled ones would just emit "no data" noise.
        profiled = [n for n, _ in app_procs if n in callgrind_targets]
        if profiled:
            generate_reports(profiled, callgrind_dir)

    try:
        # Relax HA/session timeouts (reverted in finally); the FIX-capture toggle,
        # if requested, is applied on top and reverted by the same restore.
        relax_timeouts(timeout_configs, args.slowdown_factor, original_configs)
        if args.slowdown_factor != 1:
            log(f"Relaxed HA/session timeouts x{args.slowdown_factor} for the profiling run")
        if args.capture:
            set_fix_capture_enabled(gw_config, True)
            log("FIX capture enabled in fix_order_gateway config")

        for name, bin_name, config, workdir in steps:
            if not config.is_file():
                die(f"config not found: {config}")
            config = venue_events.with_test_events(config, listener, name)
            if name in callgrind_targets:
                proc = launch_app_under_callgrind(
                    name, bin_name, config, bin_dir, log_dir, callgrind_dir=callgrind_dir, workdir=workdir
                )
            else:
                log_file = log_dir / f"{name}.log"
                cwd = str(workdir) if workdir is not None else str(log_dir)
                log(f"Starting {name} (unprofiled) ...")
                with open(log_dir / f"{name}.stdout", "w", encoding="utf-8") as stdout_fh:
                    # Not in a with block: it outlives this function. The component, unprofiled, which runs until shutdown_processes stops it.
                    # pylint: disable-next=consider-using-with
                    proc = subprocess.Popen(
                        [str(bin_dir / bin_name), str(log_file), str(config)] + ["--trading-day", str(TRADING_DAY)],
                        cwd=cwd, stdout=stdout_fh, stderr=subprocess.STDOUT
                    )
                log(f"  {name} PID {proc.pid}")

            app_procs.append((name, proc))
            venue_events.keep_reading(listener, STARTUP_DELAY)
            # The profiled matching engine must be the one that leads, or the profile records an engine doing almost
            # nothing. Under callgrind it is far slower than the other, which would otherwise often win the first
            # election, so the other is not started until the profiled one leads. An engine leads only once it has
            # caught up from a sequencer, so the sequencers are started before this wait, not after it.
            if name == "sequencer_secondary":
                wait_for_the_profiled_engine_to_lead(app_procs, listener)

        # A component that died at launch (a bad configuration, a port in use, a missing library) stops the run at once; one
        # still starting is waited for, by its test events, which takes callgrind's slowdown into account.
        leaders = start_trading_once_ready(prefix, app_procs, listener, gateway_under_test, READY_TIMEOUT)
        if leaders.matching_engine != "matching_engine_primary":
            die(f"{leaders.matching_engine} leads, not matching_engine_primary, which is the one profiled")

        if args.gateway == "binary":
            run_binary_load_session(bin_dir, callgrind_dir, args.burst, args.clients, args.rate,
                                    port=gateway_listen_port(prefix, "binary", "a"), timeout=ORDER_TIMEOUT)
        else:
            # Each client logs on as a comp id of its own: clients that shared one would be one session to the venue.
            run_fix8_session(me_metrics_port, gateway_metrics_port, args.burst, args.clients,
                             [fix8_config_for_client(prefix, "a", comp_id) for comp_id in fix8_comp_ids(args.clients)],
                             client_log_dir=log_dir, capture_client_logs=False, listener=listener, logon_timeout=LOGON_TIMEOUT,
                             order_timeout=ORDER_TIMEOUT * max(1, args.burst * args.clients))

        log(f"Waiting {POST_ORDER_WAIT:.0f}s for pipeline to drain ...")
        venue_events.keep_reading(listener, POST_ORDER_WAIT)
        me_accepted = read_counter(me_metrics_port, "orders_processed_total")
        gateway_counts = read_gateway_counters(gateway_metrics_port)

        full_shutdown()

    except KeyboardInterrupt:
        log("Interrupted — shutting down cleanly ...")
        full_shutdown()
        sys.exit(130)
    except BaseException:
        log("Failure — shutting down all running processes ...")
        shutdown_processes(app_procs)
        raise
    finally:
        # Revert timeout relaxation (and any FIX-capture toggle applied on top)
        # by writing back the exact pre-run config text.
        restore_configs(original_configs)
        log("Restored component configs (timeouts + FIX capture)")
        listener.close()

    total_orders = args.clients * args.burst * 1000
    # From the gateway's counters, read before it was shut down. Unread is reported as such, not as zero.
    if gateway_counts is None:
        log("=== Post-shutdown ground-truth counts ===")
        log(f"  The gateway's counters could not be read on port {gateway_metrics_port}, so whether every order was answered "
            "is not known. This says nothing about whether any order was lost.")
        return
    log("=== Post-shutdown ground-truth counts ===")
    if me_accepted is None:
        log(f"  ME-ORD        : the matching engine's orders_processed_total could not be read on port {me_metrics_port}")
    else:
        me_final = int(me_accepted)
        log(f"  ME-ORD        : {me_final:>10,} / {total_orders:,}  {count_status(me_final, total_orders)}")
    log_gateway_answers(gateway_counts, total_orders)


if __name__ == "__main__":
    main()
