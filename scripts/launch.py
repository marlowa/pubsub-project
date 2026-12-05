#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
launch.py — start one component and restart it if it dies.

Usage:
  launch.py --name NAME --run-dir DIR [options] -- COMMAND [ARG...]

Options:
  --name NAME                 Component name. Everything this script writes is named after
                              it: <name>.pid, <name>.launcher.pid, <name>.stop and
                              <name>.launcher.state. Use the same name devenv.py uses, or
                              the pid file will not be the one other tools read. Required.

  --run-dir DIR               Directory holding those four files. Created if absent. This is
                              the venue's run directory, the same one devenv.py is given.
                              Required.

  --minimum-runtime SECONDS   How long the command must survive before its exit counts as a
                              run that ended rather than a start that failed. A healthy
                              component runs for hours, so anything dying inside a couple of
                              seconds has failed to start. Default 2.0.

  --failure-sleep SECONDS     How long to wait after a failed start before trying again.
                              Long enough that a deterministic fault retries slowly instead
                              of spinning; short enough that a transient one is recovered
                              from quickly. Not applied after a normal exit, which is
                              restarted at once. Default 5.0.

  --max-consecutive-failures N
                              Give up after this many failed starts in a row, exiting 1.
                              Zero means never give up, which is the default: abandoning a
                              component guarantees there is none, where a slow retry keeps
                              trying to restore service. Reset by any start that survives
                              --minimum-runtime.

  --max-interruptions N       Give up after this many interruptions, exiting 1. An
                              interruption is the component being gone and coming back --
                              every death counts, however long it had been running. Zero is
                              the default and means never.

                              This is NOT --max-consecutive-failures with a different name.
                              That one asks whether the component can start; this one asks
                              how many times the venue has lost service because of it, and
                              nothing resets it. A component that dies every ten minutes
                              passes the first test forever and fails this one on its second
                              death.

                              Why a count and not a rate: an interruption is a period in
                              which a member can neither place an order nor cancel one, and
                              is told nothing. One is a failure and is defensible -- there
                              was a fault and recovery took as long as it took. A second
                              from the same instance is that instance being unfit to serve,
                              and no window of time makes it otherwise. Giving up hands the
                              decision to high availability: the instance stays absent for
                              longer than the promotion timeout, so its peer is granted
                              leadership and service resumes.

                              The count resets only when this script is started again, which
                              makes the period a session rather than a clock.
                              See docs/availability/process_death.md.

  --environment FILE          The environment file the component belongs to, and
  --trading-day YYYYMMDD      the trading day it was started for. Given together, they let
                              this script archive the component's files when the component
                              stops for the end of day (below). Without them it archives
                              nothing, and says so.

  -- COMMAND [ARG...]         The command to run, after a bare --. The separator is
                              conventional rather than required, but without it any leading
                              dashes in COMMAND will be read as options to this script.

Exit status:
  0   stood down as asked, by signal or by a stop file; or the component stopped for the
      end of day, and its files were archived, or there was nothing to archive them with
  1   gave up -- after --max-consecutive-failures failed starts, or --max-interruptions
      interruptions; or the component stopped for the end of day and archiving its files
      failed, which is said, with the file, in the captured output

Files it writes, all in --run-dir:
  <name>.pid              the COMPONENT's pid -- the plain file devenv.py, perf_run.py and
                          the resource monitor already read, so none of them need to know
                          this script exists. Removed on exit.
  <name>.launcher.pid     this script's own pid. Removed on exit.
  <name>.launcher.state   name, status, restart count, consecutive failed starts, how many
                          interruptions this component has caused and how many it is allowed,
                          and when it was last updated. Readable with cat.
  <name>.stop             not written by this script -- read by it. See below.

Wraps exactly one process. It knows the command line it was given and, for the end
of day only, the environment file and the trading day: not the topology, not which
instance is primary, not who leads. That ignorance is the design. A launcher that also assigned roles would have to know
the whole venue, and would become something every deployment had to run; this one
is optional, and a component started without it behaves identically.

See docs/availability/design_notes.md#ha_supervisor_role and #ha_automatic_restart.

What it does
  - Starts the command, and restarts it when it exits, for any reason but one: an exit
    with status 3 means the component stopped for the end of day, and it is not
    restarted (below).
  - Treats a death sooner than --minimum-runtime as a failed start rather than a
    normal exit, and waits --failure-sleep before trying again, so a
    deterministic fault produces a slow retry instead of a spin.
  - Writes the CHILD's pid to <run-dir>/<name>.pid, so devenv.py, perf_run.py
    and the resource monitor all keep working unchanged and never see this
    process at all. Its own pid goes to <name>.launcher.pid.
  - Counts restarts into <name>.launcher.state, so the count is readable without
    a metrics stack of any kind.

The end of day
  A component that receives the end-of-day end shuts itself down and exits with status 3,
  STOPPED_FOR_THE_END_OF_DAY. This script then does not restart it and does not count an
  interruption. Given --environment and --trading-day, it archives every file of that day
  the component wrote, as section 2.1 of docs/venue/start_and_end_of_day.md lists them,
  into <archive_dir>/<day>/<machine>/, with a listing named listing.<name>.txt, using the
  code trading_day.py end uses: each file's size and SHA-256 checksum are written before
  anything is moved, and each archived copy is checked. The captured console output, which
  this script holds open, is archived last, after this script has stopped writing to it.
  Then it exits. See docs/venue/start_and_end_of_day.md, section 4.1.

Stopping it
  Send it SIGTERM or SIGINT and it forwards that to the child, waits, and exits
  without restarting. Alternatively create <run-dir>/<name>.stop, which it
  checks before every start: that is the file to use when something other than a
  signal has to ask it to stand down.

It runs on Python 3.12, the oldest Python the project supports: the version of the
RHEL8 host, and of the Rocky 8 image that release_check.py builds and tests in.
"""

from __future__ import annotations

import argparse
import os
import signal
import subprocess
import sys
import time
from pathlib import Path

import devenv
import trading_day as trading_day_procedures

# A child that dies sooner than this did not run and stop; it failed to start. A healthy
# component runs for hours, so seconds is a generous line to draw.
DEFAULT_MINIMUM_RUNTIME_SECONDS = 2.0

# The exit status with which a component says it stopped for the end of day: it is not restarted, and its files are
# archived (docs/venue/start_and_end_of_day.md, section 4.2, decision 5).
STOPPED_FOR_THE_END_OF_DAY = 3

# How long to wait after a failed start before trying again. Long enough that a component
# failing deterministically retries slowly rather than spinning, short enough that a
# transient cause is recovered from quickly.
DEFAULT_FAILURE_SLEEP_SECONDS = 5.0


def log(message: str) -> None:
    """Write a timestamped line, flushed, so it interleaves correctly with the child's output."""
    print(f"[{time.strftime('%H:%M:%S')}] launch({log.name}): {message}", flush=True)


log.name = "?"


class Launcher:
    """Starts one command and restarts it when it exits."""

    def __init__(self, name: str, run_dir: Path, command: list, minimum_runtime: float,
                 *, failure_sleep: float, max_consecutive_failures: int, max_interruptions: int = 0,
                 environment_file: Path | None = None, trading_day: int | None = None) -> None:
        self.name = name
        self.run_dir = run_dir
        self.command = command
        self.minimum_runtime = minimum_runtime
        self.failure_sleep = failure_sleep
        self.max_consecutive_failures = max_consecutive_failures
        self.max_interruptions = max_interruptions
        # What archiving the component's files at the end of day needs; None when this script was not told.
        self.environment_file = environment_file
        self.trading_day = trading_day

        self.child = None
        self.stopping = False
        self.restarts = 0
        self.consecutive_failures = 0

        # Times the venue has lost this component and had it back. Unlike consecutive_failures
        # this is never reset by a healthy run: a component that dies every ten minutes is not
        # recovering, it is interrupting service on a slow cycle.
        self.interruptions = 0

    # -- file locations ------------------------------------------------------

    @property
    def child_pid_path(self) -> Path:
        """Where the CHILD's pid goes. Deliberately the plain <name>.pid that everything else
        already reads, so no other tool has to learn that a launcher exists."""
        return self.run_dir / f"{self.name}.pid"

    @property
    def launcher_pid_path(self) -> Path:
        """The file holding this launcher's own pid, kept apart from the child's, which is what everything else reads."""
        return self.run_dir / f"{self.name}.launcher.pid"

    @property
    def stop_path(self) -> Path:
        """The file whose existence asks this launcher to stop its child and not start it again."""
        return self.run_dir / f"{self.name}.stop"

    @property
    def state_path(self) -> Path:
        """The file in which this launcher records its child's state: its name and status, how many times it has been
        restarted, how many starts have failed in a row, how many times it has been interrupted and the most allowed, the
        launcher's own pid, and when the file was last written."""
        return self.run_dir / f"{self.name}.launcher.state"

    # -- signals -------------------------------------------------------------

    def install_signal_handlers(self) -> None:
        """Forward a stop request to the child rather than dying and orphaning it.

        Without this the child outlives its launcher: it is reparented and keeps running,
        which for a matching engine means several gigabytes held by a process nothing is
        managing any more.
        """
        signal.signal(signal.SIGTERM, self.on_stop_signal)
        signal.signal(signal.SIGINT, self.on_stop_signal)

    def on_stop_signal(self, signal_number: int, _frame) -> None:
        """Remember that this was asked for, so the child's exit is not treated as a crash."""
        self.stopping = True
        log(f"received signal {signal_number}; forwarding to child and standing down")
        self.terminate_child(signal_number)

    def terminate_child(self, signal_number: int) -> None:
        """Sends @p signal_number to the child if it is still running, logging it if the signal could not be sent."""
        if self.child is None or self.child.poll() is not None:
            return
        try:
            self.child.send_signal(signal_number)
        except OSError as error:
            log(f"could not signal child: {error}")

    # -- state ---------------------------------------------------------------

    def write_state(self, status: str) -> None:
        """Record what has happened, in a form readable with cat.

        Written to a file rather than published as a metric because monitoring must not be
        something this depends on: the venue's default configuration has no Prometheus at
        all. Anything that wants these numbers can read them; nothing has to.
        """
        text = "\n".join([
            f"name={self.name}",
            f"status={status}",
            f"restarts={self.restarts}",
            # Failed starts *before* the current attempt. A running child that was
            # preceded by failures still shows them, which is the history worth seeing;
            # the count resets only once a child has run past --minimum-runtime.
            f"consecutive_failed_starts={self.consecutive_failures}",
            f"interruptions={self.interruptions}",
            f"max_interruptions={self.max_interruptions}",
            f"launcher_pid={os.getpid()}",
            f"updated={time.strftime('%Y-%m-%d %H:%M:%S')}",
            "",
        ])
        self.state_path.write_text(text)

    def remove_file(self, path: Path) -> None:
        """Deletes @p path, and passes over its not being there or not being deletable: the launcher is stopping either way."""
        try:
            path.unlink()
        except OSError:
            pass

    # -- the loop ------------------------------------------------------------

    def stop_requested(self) -> bool:
        """Whether this launcher has been asked to stop, by a signal or by the stop file."""
        return self.stopping or self.stop_path.exists()

    def start_child(self) -> bool:
        """Start the command. Returns False when it could not be started at all."""
        try:
            # Not a context manager: the supervise loop owns this child's lifetime, which
            # outlives this function by design.
            # Not in a with block: it outlives this function. The component this launcher supervises, which runs until it exits or is stopped.
            # pylint: disable-next=consider-using-with
            self.child = subprocess.Popen(self.command)
        except OSError as error:
            log(f"could not start {self.command[0]}: {error}")
            return False
        self.child_pid_path.write_text(str(self.child.pid))
        log(f"started pid {self.child.pid}")
        return True

    # Signals that mean the process broke, as distinct from ones that mean somebody stopped it.
    # SIGTERM and SIGINT are how this launcher and devenv.py ask a component to go, and SIGKILL is
    # how ha_test.py kills one on purpose -- none of those is news. The rest are.
    CRASH_SIGNALS = {
        signal.SIGSEGV: "invalid memory access",
        signal.SIGBUS: "bad memory alignment or a truncated mapping",
        signal.SIGABRT: "abort() -- a deliberate stop, an assertion, or an uncaught exception",
        signal.SIGFPE: "arithmetic fault",
        signal.SIGILL: "illegal instruction",
        signal.SIGSYS: "bad system call",
        signal.SIGTRAP: "trap",
    }

    def wait_for_child(self) -> tuple:
        """Wait for the child, returning (exit status description, seconds it ran).

        A crash signal is named and explained rather than reported as a number. This used to say
        "killed by signal 11" in the same words and at the same level as an ordinary stop, so a
        component that segfaulted looked exactly like one that had been asked to exit -- which is
        how a sequencer crash went unnoticed for a week. See docs/bug_list.md, BUG-0057.

        This is the primary detector, not the coredumpctl scan that devenv.py runs at start: the
        exit status is here whether or not a core was written, and `ulimit -c` is 0 in some launch
        contexts. A crash with no core still gets reported.
        """
        started_at = time.monotonic()
        returncode = self.child.wait()
        ran_for = time.monotonic() - started_at
        if returncode >= 0:
            return (f"exit status {returncode}", ran_for)

        signal_number = -returncode
        try:
            name = signal.Signals(signal_number).name
        except ValueError:
            name = f"signal {signal_number}"
        meaning = self.CRASH_SIGNALS.get(signal_number)
        if meaning is None:
            return (f"killed by {name}", ran_for)

        log(f"*** {self.name} CRASHED: {name} -- {meaning}")
        log("*** This is not a shutdown. A core may have been written; look for it with:")
        log(f"***     coredumpctl list | grep {self.name}")
        log("*** and keep the backtrace, which outlives the binary: coredumpctl info <pid>")
        return (f"CRASHED with {name}", ran_for)

    def run(self) -> int:
        """Set up, supervise until stood down, and clean up the pid files whatever happens.

        The cleanup is in a finally block because a stale <name>.pid outlives the process it
        names, and devenv.py reads that file to decide whether a component is running.
        """
        self.install_signal_handlers()
        self.run_dir.mkdir(parents=True, exist_ok=True)
        self.launcher_pid_path.write_text(str(os.getpid()))
        self.write_state("starting")

        try:
            return self.supervise()
        finally:
            self.remove_file(self.launcher_pid_path)
            self.remove_file(self.child_pid_path)

    def supervise(self) -> int:
        """Start the child, wait for it, and start it again, until asked to stop.

        Returns 0 when stood down as asked, 1 when it gave up after too many failed starts.
        """
        while True:
            if self.stop_requested():
                log("stop requested before start; standing down")
                self.write_state("stopped")
                return 0

            if not self.start_child():
                self.consecutive_failures += 1
                if self.give_up():
                    return 1
                self.write_state("failed to start")
                time.sleep(self.failure_sleep)
                continue

            self.write_state("running")
            description, ran_for = self.wait_for_child()
            self.remove_file(self.child_pid_path)

            if self.child.returncode == STOPPED_FOR_THE_END_OF_DAY:
                log(f"child ended ({description}) after {ran_for:.1f}s: it stopped for the end of day, and is not restarted")
                return self.archive_for_the_end_of_day()

            if self.stop_requested():
                log(f"child ended ({description}) after a stop request; not restarting")
                self.write_state("stopped")
                return 0

            self.restarts += 1
            self.interruptions += 1
            if self.give_up_for_interruptions(description, ran_for):
                return 1
            if ran_for < self.minimum_runtime:
                self.consecutive_failures += 1
                log(f"child ended ({description}) after only {ran_for:.1f}s -- treating as a "
                    f"failed start, consecutive failures {self.consecutive_failures}")
                if self.give_up():
                    return 1
                self.write_state("failed start")
                time.sleep(self.failure_sleep)
            else:
                self.consecutive_failures = 0
                log(f"child ended ({description}) after {ran_for:.1f}s -- restarting")
                self.write_state("restarting")

    def archive_for_the_end_of_day(self) -> int:
        """Archive every file of the day the component wrote, the captured console output last. Returns this script's exit
        status: 0 when every file was archived, or there was nothing to archive them with; 1 when archiving failed.

        The code that lists, checks and moves the files is trading_day.py's, which sits beside this script in the
        directory devenv.py starts it from."""
        if self.environment_file is None or self.trading_day is None:
            log("its files are not archived: this launcher was not given --environment and --trading-day")
            self.write_state("stopped for the end of day; files not archived")
            return 0
        self.write_state("stopped for the end of day; archiving its files")
        env = devenv.load_env(self.environment_file)
        install_dir, log_dir, _ = devenv.resolve_paths(env)
        archive = trading_day_procedures.day_archive(env, self.trading_day)
        listing = f"listing.{self.name}.txt"
        heading = (f"The files of {self.name} of trading day {self.trading_day} on {archive.name}, archived by its launcher when it "
                   "stopped for the end of day")
        captured = devenv.captured_output_path(log_dir, self.name, self.trading_day)
        files = [path for path in trading_day_procedures.files_of_the_component(env, install_dir, self.name, self.trading_day) if path != captured]
        log(f"archiving {len(files)} file(s) of {self.name} of trading day {self.trading_day} into {archive}, listed in {listing}")
        if trading_day_procedures.archive_files(install_dir, archive, listing, heading, files) is None:
            self.write_state("stopped for the end of day; archiving its files FAILED")
            return 1
        trading_day_procedures.remove_empty_wal_directories(env, install_dir, self.name)
        if captured.is_file():
            log(f"archived; the captured console output, {captured}, is archived last, and nothing more is written to it")
            sys.stdout.flush()
            sys.stderr.flush()
            nowhere = os.open(os.devnull, os.O_WRONLY)
            os.dup2(nowhere, sys.stdout.fileno())
            os.dup2(nowhere, sys.stderr.fileno())
            os.close(nowhere)
            if trading_day_procedures.archive_files(install_dir, archive, listing, heading, [captured]) is None:
                self.write_state(f"stopped for the end of day; archiving {captured} FAILED")
                return 1
        self.write_state(f"stopped for the end of day; its files are archived in {archive}")
        return 0

    def give_up(self) -> bool:
        """Whether to stop trying. Zero means never give up, which is the default.

        Giving up leaves the component down, so it is off unless asked for: a slow retry
        keeps trying to restore service, where abandoning it guarantees there is none.
        """
        if self.max_consecutive_failures <= 0:
            return False
        if self.consecutive_failures < self.max_consecutive_failures:
            return False
        log(f"giving up after {self.consecutive_failures} consecutive failed starts")
        self.write_state("gave up")
        return True

    def give_up_for_interruptions(self, description: str, ran_for: float) -> bool:
        """Whether this component has interrupted the venue often enough to be taken out of service.

        An interruption is the component being gone and coming back. Every death is one, whatever
        it had been running for: a slow flap interrupts service just as surely as a fast one, and
        is harder to notice because each individual recovery looks like a success.

        Not restarting is the point rather than a side effect. The instance then stays absent for
        longer than its peer's promotion timeout, so high availability grants leadership elsewhere
        and service resumes -- which is the outcome a member should have had at the first fault. A
        supervisor that keeps restoring an unfit instance prevents that from ever happening.
        """
        if self.max_interruptions <= 0:
            return False
        if self.interruptions < self.max_interruptions:
            log(f"child ended ({description}) after {ran_for:.1f}s -- interruption {self.interruptions} "
                f"of {self.max_interruptions} before this component is taken out of service")
            return False
        log(f"child ended ({description}) after {ran_for:.1f}s -- that is interruption {self.interruptions}, "
            f"and the limit is {self.max_interruptions}. NOT restarting: this component has interrupted the "
            f"venue too often to be trusted with it, and staying absent is what lets its peer take over. "
            f"Restart this launcher to put it back.")
        self.write_state("gave up -- too many interruptions")
        return True


def parse_arguments(argv: list) -> argparse.Namespace:
    """Parse the launcher's own options, and the command that follows a bare --."""
    parser = argparse.ArgumentParser(
        description="Start one component and restart it if it dies.",
        epilog="The command to run follows a bare --, e.g.  launch.py --name me --run-dir run -- ./matching_engine cfg.toml")
    parser.add_argument("--name", required=True,
                        help="component name, used for the pid, stop and state file names")
    parser.add_argument("--run-dir", required=True, type=Path,
                        help="directory holding the pid, stop and state files")
    parser.add_argument("--minimum-runtime", type=float, default=DEFAULT_MINIMUM_RUNTIME_SECONDS,
                        help="a child that dies sooner than this counts as a failed start "
                             f"(default: {DEFAULT_MINIMUM_RUNTIME_SECONDS})")
    parser.add_argument("--failure-sleep", type=float, default=DEFAULT_FAILURE_SLEEP_SECONDS,
                        help="seconds to wait after a failed start before retrying "
                             f"(default: {DEFAULT_FAILURE_SLEEP_SECONDS})")
    parser.add_argument("--max-consecutive-failures", type=int, default=0,
                        help="give up after this many failed starts in a row; 0 means never give up (default: 0)")
    parser.add_argument("--max-interruptions", type=int, default=0,
                        help="give up after this many interruptions -- deaths, however long the component had "
                             "been running; 0 means never (default: 0)")
    parser.add_argument("--environment", type=Path,
                        help="the environment file the component belongs to; with --trading-day, its files are archived when it "
                             "stops for the end of day")
    parser.add_argument("--trading-day", type=int,
                        help="the trading day the component was started for, YYYYMMDD")
    parser.add_argument("command", nargs=argparse.REMAINDER,
                        help="the command to run, after a bare --")

    arguments = parser.parse_args(argv)
    command = arguments.command
    if command and command[0] == "--":
        command = command[1:]
    if not command:
        parser.error("no command given; put it after a bare --")
    arguments.command = command
    return arguments


def main() -> int:
    """Build a Launcher from the command line and run it until it stands down."""
    arguments = parse_arguments(sys.argv[1:])
    log.name = arguments.name
    launcher = Launcher(arguments.name, arguments.run_dir, arguments.command,
                        arguments.minimum_runtime, failure_sleep=arguments.failure_sleep,
                        max_consecutive_failures=arguments.max_consecutive_failures, max_interruptions=arguments.max_interruptions,
                        environment_file=arguments.environment, trading_day=arguments.trading_day)
    return launcher.run()


if __name__ == "__main__":
    sys.exit(main())
