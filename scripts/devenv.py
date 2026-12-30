#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
devenv.py — manage the pubsub developer sandbox.

Subcommands:
  start              Start all components in dependency order.
  stop               Stop all running components (reverse startup order).
  status             Show running/stopped status for each component.
  restart [name]     Stop and re-start all components, or one named component.

The trading day:
  start gives every component the trading day on its command line (--trading-day YYYYMMDD), records it in
  [run_dir]/trading_day so that a component started or restarted on its own gets the same day. Once every
  component is running, start asks the leading sequencer for the start of day, then pre-open, then open, by calling
  operator_requests.start_trading_day (scripts/operator_requests.py). That function sends the same requests as the
  operator's tool, scripts/trading_phase.py start-day; devenv.py calls the function directly and does not run the tool.
  Until pre-open the venue refuses every member's command. The day is --trading-day
  if given; otherwise the day recorded by the last start, unless --fresh-wal starts a new WAL; otherwise today's date
  on this machine, which is a convenience of the development sandbox only (docs/venue/start_and_end_of_day.md).
  --no-start-day starts the components and leaves the trading day unstarted.

Options:
  --env PATH         Environment TOML (default: environments/dev.toml).
  --no-ha            Skip components marked ha_only = true.  Refused when the environment
                     file still says [ha] enabled = true, because the deployed configs
                     would then expect components this flag does not start.
  --delay SECONDS    Sleep between component starts (default: 1.0).
  --debug            Override applog_level to 'debug' in C++ configs before starting.
  --supervised       Start each component under scripts/launch.py, so that a component
                     which dies is restarted. Off by default. The launcher owns
                     <name>.pid and writes the COMPONENT's pid there, so status, perf
                     and the resource monitor are unaffected; the launcher's own pid
                     goes to <name>.launcher.pid, and stop signals that.

PID files are written to [run_dir]/<name>.pid as configured in the env TOML.
Each component's application log is [log_dir]/<name>.<trading day>.log, and what it writes to its standard output and
standard error is captured in [log_dir]/<name>.<trading day>.stdout, so that two trading days never share a file
(docs/venue/start_and_end_of_day.md, decision 2).
Both directories are created automatically on first start.

The database password is read from PUBSUB_APP_DB_PASSWORD; if not set it falls
back to the dev default used by export_credentials.py.

Java components (admin_service, fix_test_client) are launched with
  java -jar <jar> [<config>]
where <config> is appended as the first positional argument when the component
defines a 'config' key in the env TOML.  C++ components are launched with
  <binary> <log_file> <config>
as before.
"""

from __future__ import annotations
import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path

import development_kafka
import development_schema_registry
import environment_components
import environment_file
import kafka_administration
import operator_requests
import schema_registry
import target_platform
from toml_parser import toml_module

# A sandbox aid, and deliberately not staged into a release: on a target host there is no source
# tree to compare against and the check would be a no-op anyway. Absent means silent rather than
# broken. See scripts/deployment_freshness.py and docs/bug_list.md, BUG-0015.
try:
    import deployment_freshness
except ImportError:  # pragma: no cover -- running from a deployed release
    deployment_freshness = None

# Likewise a sandbox aid. On a target host the launcher's own crash reporting is what matters, and
# coredumpctl may not be readable by the account the venue runs as. See scripts/crash_reports.py.
try:
    import crash_reports
except ImportError:  # pragma: no cover -- running from a deployed release
    crash_reports = None

_SCRIPT_DIR       = Path(__file__).resolve().parent
# The tree above scripts/. Sibling scripts are reached through the script directory;
# everything the project owns -- environments/, db/, installed/ -- hangs off here.
_PROJECT_ROOT     = _SCRIPT_DIR.parent
_DEFAULT_ENV_FILE = _PROJECT_ROOT / "environments" / "dev.toml"
# The same two, for scripts that use this module: scripts/trading_day.py reads the environment file as this one does.
PROJECT_ROOT      = _PROJECT_ROOT
# The alerts Prometheus raises about the venue, beside the environment files in the installed directory.
ALERT_RULES_FILE  = "alert_rules.yml"
DEFAULT_ENV_FILE  = _DEFAULT_ENV_FILE
_STARTUP_DELAY    = 1.0   # seconds between component starts
_START_DAY_TIMEOUT = 120.0  # seconds to keep asking for the start of day and pre-open: until a sequencer leads and an engine has acted on it
_SHUTDOWN_TIMEOUT = 10.0  # seconds to wait after SIGTERM before SIGKILL


# ── TOML helpers ──────────────────────────────────────────────────────────────



def load_env(path: Path) -> dict:
    """The settings of the environment whose file is at path, combined with the file it starts from, as a nested dict. The file's
    absolute path is kept under the key environment_file, which no environment file uses, so that a launcher can be told which file its component belongs to."""
    env = environment_file.read_environment(path).settings
    env["environment_file"] = str(Path(path).resolve())
    return env


def resolve_paths(env: dict) -> tuple[Path, Path, Path]:
    """Return (install_dir, log_dir, run_dir) as absolute Paths.

    A relative path names a directory in the project tree, and on Rocky or Red Hat 8 its first directory carries the
    platform's suffix, as the directory build.py stages into does: see target_platform.environment_path()."""
    install_dir = target_platform.environment_path(_PROJECT_ROOT, env["paths"]["install_dir"])
    log_dir     = target_platform.environment_path(_PROJECT_ROOT, env["paths"]["log_dir"])
    run_dir     = target_platform.environment_path(_PROJECT_ROOT, env["paths"]["run_dir"])
    return install_dir, log_dir, run_dir


def archive_dir(env: dict) -> Path:
    """Where scripts/trading_day.py end archives each trading day's files: [paths] archive_dir in the environment file,
    as an absolute Path."""
    configured = env["paths"].get("archive_dir")
    if not configured:
        sys.exit("error: the environment file has no [paths] archive_dir, which says where each trading day's files are archived")
    return target_platform.environment_path(_PROJECT_ROOT, configured)


def startup_order(env: dict, ha_enabled: bool) -> list[str]:
    """Return component names in launch order, without those the environment has switched off, and optionally without ha_only entries."""
    names = [name for name in env["startup_order"]["components"] if environment_components.is_switched_on(env, name)]
    if not ha_enabled:
        components = env["components"]
        names = [name for name in names if not components[name].get("ha_only", False)]
    return names


# ── PID file helpers ──────────────────────────────────────────────────────────

def _pid_path(run_dir: Path, name: str) -> Path:
    """Return the path of the PID file for the named component."""
    return run_dir / f"{name}.pid"


def write_pid(run_dir: Path, name: str, pid: int) -> None:
    """Write pid to the PID file for the named component."""
    _pid_path(run_dir, name).write_text(str(pid))


def launcher_pid_path(run_dir: Path, name: str) -> Path:
    """Where launch.py records its own pid, distinct from the component's.

    A supervised component has two processes: the launcher and the component it started.
    <name>.pid always names the component -- so status, perf and the resource monitor need no
    knowledge of any of this -- and the launcher goes here.
    """
    return run_dir / f"{name}.launcher.pid"


def read_launcher_pid(run_dir: Path, name: str) -> int | None:
    """The launcher's pid, or None when the component is not supervised."""
    path = launcher_pid_path(run_dir, name)
    if not path.is_file():
        return None
    try:
        return int(path.read_text().strip())
    except (ValueError, OSError):
        return None


def read_pid(run_dir: Path, name: str) -> int | None:
    """Return the PID from the PID file for name, or None if absent or unreadable."""
    path = _pid_path(run_dir, name)
    if not path.exists():
        return None
    try:
        return int(path.read_text().strip())
    except ValueError:
        return None


def remove_pid(run_dir: Path, name: str) -> None:
    """Delete the PID file for the named component if it exists."""
    _pid_path(run_dir, name).unlink(missing_ok=True)


def is_pid_alive(pid: int) -> bool:
    """Return True if a process with the given pid exists and is reachable."""
    try:
        os.kill(pid, 0)
        return True
    except (ProcessLookupError, PermissionError):
        return False


# ── Process management ────────────────────────────────────────────────────────

def build_command(
    name: str, comp: dict, install_dir: Path, log_dir: Path, run_dir: Path, *, debug: bool = False,
) -> tuple[list[str], Path]:
    """Return (command_list, working_dir) for a component.

    For C++ binaries the command is: <binary> <log_file> <config>.
    For JAR components the command is: java [-Djavax.net.debug=...] -Dlog.file=<log_file> -jar <jar> [<config>] [--trading-day <day>],
    or -cp <jar> <main class> in place of -jar <jar> when the component names its main_class,
    where the resolved config path is appended as the first positional argument only when
    the component defines a 'config' key in the env TOML, and the trading day only when it sets
    takes_trading_day = true.  When debug=True, the JVM
    flag -Djavax.net.debug=ssl:handshake:data is added to expose MINA/SSL details.
    The servers the development environment runs for itself, Kafka and the schema registry, have commands of their own.
    For 'command' components the tool is taken from PATH and its args used verbatim.
    """
    workdir = (install_dir / comp["workdir"]).resolve()
    if "development_server" in comp:
        try:
            command = (development_kafka.server_command(install_dir) if name == development_kafka.COMPONENT
                       else development_schema_registry.server_command(name, install_dir))
        except kafka_administration.KafkaError as error:
            sys.exit(f"error: {error}")
    elif "command" in comp:
        # An external tool, found on PATH rather than installed into install_dir --
        # Prometheus is the one such component. Its arguments are given verbatim in the env
        # TOML because they follow that tool's own conventions, not this project's
        # <log> <config> pair. {run_dir} and {install_dir} are substituted so a path can be
        # written without knowing where the tree was deployed.
        command = [comp["command"]] + [
            argument.format(run_dir=run_dir, install_dir=install_dir) for argument in comp.get("args", [])
        ]
    elif "jar" in comp:
        jar_path = (install_dir / comp["jar"]).resolve()
        command = ["java"]
        if debug:
            command.append("-Djavax.net.debug=ssl:handshake:data")
        # These are web programs, which log to a file of their own and write nothing to their console.
        command.append(f"-Dlog.file={application_log_path(log_dir, name, recorded_trading_day(run_dir))}")
        # A jar that holds several programs is started by the name of the one wanted.
        command.extend(["-cp", str(jar_path), comp["main_class"]] if "main_class" in comp else ["-jar", str(jar_path)])
        if "config" in comp:
            command.append(str((install_dir / comp["config"]).resolve()))
        # A JAR component that takes part in the trading day, the administration service, is given the day as every
        # C++ component is, so that it stops at the end of that day (docs/venue/start_and_end_of_day.md, section 4.4,
        # decision 11). The environment marks it; the others take only their own arguments.
        if comp.get("takes_trading_day", False):
            command.extend(["--trading-day", str(recorded_trading_day(run_dir))])
    else:
        binary_path = (install_dir / comp["binary"]).resolve()
        day         = recorded_trading_day(run_dir)
        config_path = (install_dir / comp["config"]).resolve()
        # Every component is given the trading day, and holds every file it writes during the day to it
        # (docs/venue/start_and_end_of_day.md, decision 1).
        command = [str(binary_path), str(application_log_path(log_dir, name, day)), str(config_path), "--trading-day", str(day)]
    return command, workdir


def component_process_environment(env: dict, name: str, comp: dict, install_dir: Path) -> dict[str, str]:
    """The whole environment a component's process is started with: this script's, the variables component_environment gives it, and
    the installation's library directories in front of LD_LIBRARY_PATH, so that its shared libraries are found."""
    # GNUInstallDirs uses lib64 on RHEL8; include both so the .so is found
    # regardless of platform without needing to probe which one CMake chose.
    lib_dirs = [str(d) for d in (install_dir / "lib64", install_dir / "lib") if d.is_dir()]
    child_env = {**os.environ, **component_environment(env, name, comp, install_dir)}
    existing_ldpath = child_env.get("LD_LIBRARY_PATH", "")
    ldpath = ":".join(lib_dirs)
    child_env["LD_LIBRARY_PATH"] = f"{ldpath}:{existing_ldpath}" if existing_ldpath else ldpath
    return child_env


def component_environment(env: dict, name: str, comp: dict, install_dir: Path) -> dict[str, str]:
    """The environment variables a component is given besides those of this script: the passwords its entry names that are not set
    already, and what the development environment's own servers need."""
    variables = {}
    for variable in comp.get("passwords", []):
        password = environment_components.password(env, variable)
        if password is not None:
            variables[variable] = password
    if "development_server" in comp:
        variables.update(development_kafka.server_environment(env, install_dir) if name == development_kafka.COMPONENT
                         else development_schema_registry.server_environment(name, env))
    return variables


_TRADING_DAY_FILE = "trading_day"


def application_log_path(log_dir: Path, name: str, trading_day: int) -> Path:
    """The application log of component name for trading_day, such as sequencer_primary.20261116.log, which Quill writes for a C++
    component and Logback for a Java one. Both append to a file that exists, so the day in the name is what keeps
    two days out of one file (docs/venue/start_and_end_of_day.md, decision 2). A log rotated by size keeps the same start, with a number before .log."""
    return log_dir / f"{name}.{trading_day}.log"


def captured_output_path(log_dir: Path, name: str, trading_day: int) -> Path:
    """Where what component name writes to its standard output and standard error on trading_day is captured."""
    return log_dir / f"{name}.{trading_day}.stdout"


def recorded_trading_day(run_dir: Path) -> int:
    """The trading day the last full start recorded in run_dir, which every component is started for."""
    path = run_dir / _TRADING_DAY_FILE
    try:
        return int(path.read_text(encoding="utf-8").strip())
    except (OSError, ValueError):
        sys.exit(f"error: no trading day is recorded in {path}; start the whole venue with 'devenv.py start', which records one")


def choose_trading_day(run_dir: Path, given: int | None, fresh_wal: bool) -> int:
    """The trading day for a full start: the one given; else the one recorded by the last start, which the WAL kept from
    it belongs to; else, for a new WAL, today's date on this machine."""
    if given is not None:
        return given
    path = run_dir / _TRADING_DAY_FILE
    if not fresh_wal and path.is_file():
        return recorded_trading_day(run_dir)
    return int(time.strftime("%Y%m%d"))


def start_the_trading_day(install_dir: Path, trading_day: int) -> None:
    """Asks for the start of day and for pre-open, each sent again until accepted; exits if the venue does not open."""
    print(f"=== starting trading day {trading_day} ===")
    if not operator_requests.start_trading_day(install_dir, trading_day, "devenv", timeout=_START_DAY_TIMEOUT):
        sys.exit(f"error: trading day {trading_day} did not start; the components are running, and every member's command is refused. "
                 "See the lines above, and the sequencers' Quill logs")
    print(f"trading day {trading_day} is open")


# The number of interruptions after which the supervisor stops restarting a component; with --supervised it is
# passed to each launcher as launch.py --max-interruptions.
#
# An interruption is one occasion on which the component dies and the launcher starts it again. While an instance
# that leads is down and being restarted, it still holds the lead, because it comes back within its lease period, so
# its peer does not take over. For that time a member can neither place an order nor cancel one, and the venue tells
# the member nothing: its orders are accepted and held, with no execution report.
#
# One interruption is treated as a fault, and the instance is restarted. A second one from the same instance is
# treated as a sign that the instance is unfit, and the launcher gives up: it writes "gave up" to the component's
# launcher state file and exits. The instance then stays down for longer than a lease period, so its peer takes the
# lead with the arbiter's vote, and service resumes on the peer. That is what the member should have had at the first
# fault.
#
# The count is not reset after a quiet period. Every interruption since the launcher was started counts, however far
# apart they are, and only starting the launcher again resets the count to zero. The reasoning, and why no time window
# is used, is in docs/availability/process_death.md, section "A slow flap is a loss of service, and the instance is
# judged for it".
MAX_INTERRUPTIONS_PER_SESSION = 2


def start_one(
    name: str, comp: dict,
    install_dir: Path, log_dir: Path, run_dir: Path,
    *, delay: float, debug: bool = False, supervised: bool = False, env: dict,
) -> None:
    """Start a single component, writing a PID file on success.

    With supervised=True the component is started under scripts/launch.py, which restarts it
    if it dies. The launcher then owns <name>.pid and writes the COMPONENT's pid there, so
    status, perf_run.py and the resource monitor are unaffected and need to know nothing about
    it. Supervision is off by default: a component started without it behaves identically,
    which is what keeps the launcher optional.

    If the component is already running the start is skipped.  The process is
    launched with its working directory set to comp['workdir'] (created if
    absent) and with install_dir/lib prepended to LD_LIBRARY_PATH so that
    libpubsub_itc_fw.so is found at runtime.  It is also given the variables
    component_environment() makes.  stdout and stderr are redirected
    to log_dir/<name>.<trading day>.stdout.
    """
    existing_pid = read_pid(run_dir, name)
    if existing_pid is not None and is_pid_alive(existing_pid):
        print(f"  {name}: already running (PID {existing_pid}) — skipping")
        time.sleep(delay)
        return

    command, workdir = build_command(name, comp, install_dir, log_dir, run_dir, debug=debug)

    # Start every process in the machine's background CPU tier.  deploy.py
    # generates the wrapper from the resolved layout; a deployment that predates
    # it simply runs unwrapped, as before.  This is what covers the JVM
    # components, which cannot mask themselves the way the C++ ones do, and the
    # window before a C++ main() is entered.
    background_wrapper = run_dir / "background_tier"
    if background_wrapper.is_file() and os.access(background_wrapper, os.X_OK):
        command = [str(background_wrapper)] + command

    stdout_path = captured_output_path(log_dir, name, recorded_trading_day(run_dir))

    if "binary" in comp:
        binary_path = (install_dir / comp["binary"]).resolve()
        if not binary_path.is_file():
            sys.exit(f"error: binary not found for {name}: {binary_path}")
    elif "jar" in comp:
        jar_path = (install_dir / comp["jar"]).resolve()
        if not jar_path.is_file():
            sys.exit(f"error: JAR not found for {name}: {jar_path}")
    elif "command" in comp:
        # Warn and skip rather than exit. An external tool is not part of this project's
        # build, so a machine that has not installed it is a normal state, not a broken
        # deployment -- and the venue must still come up. Refusing to start a trading system
        # because a monitoring tool is absent gets the priority exactly backwards.
        if shutil.which(comp["command"]) is None:
            print(f"  {name}: '{comp['command']}' not found on PATH — skipping")
            return

    workdir.mkdir(parents=True, exist_ok=True)

    child_env = component_process_environment(env, name, comp, install_dir)

    if supervised:
        # launch.py restarts the component if it dies. It is put in front of the command
        # rather than given knowledge of the venue: it wraps one process, knows only the
        # command line below, and has no idea what a primary or a leader is.
        # The environment file and the trading day let it archive the component's files when the component stops for the
        # end of day (docs/venue/start_and_end_of_day.md, section 4.1).
        archiving = ["--environment", env["environment_file"], "--trading-day", str(recorded_trading_day(run_dir))] if "environment_file" in env else []
        command = [sys.executable, str(_SCRIPT_DIR / "launch.py"),
                   "--name", name, "--run-dir", str(run_dir),
                   "--max-interruptions", str(MAX_INTERRUPTIONS_PER_SESSION)] + archiving + ["--"] + list(command)

    with stdout_path.open("w") as stdout_file:
        # Not in a with block: it outlives this function. The component, which runs until the venue is stopped; its pid is written for devenv.py stop.
        proc = subprocess.Popen(
            command,
            cwd=str(workdir),
            stdout=stdout_file,
            stderr=subprocess.STDOUT,
            env=child_env,
        )

    if supervised:
        # Deliberately NOT written here. launch.py puts the component's pid in <name>.pid --
        # writing the launcher's pid there instead would point every other tool at the wrapper,
        # and the two would race to own the same file.
        pass
    else:
        write_pid(run_dir, name, proc.pid)
    time.sleep(delay)

    # Report what actually happened, not merely what was launched. Popen succeeds as soon as
    # the fork does, so a process that exits immediately -- a port already taken, a config it
    # will not parse -- was previously announced as started, left a PID file behind, and was
    # only discovered later by `status` or by wondering why nothing worked.
    if not is_pid_alive(proc.pid):
        remove_pid(run_dir, name)
        print(f"  {name} — FAILED: exited immediately (see {stdout_path})")
        return

    print(f"  {name} — PID {proc.pid}")


def stop_supervised(name: str, run_dir: Path, launcher_pid: int, timeout: float) -> None:
    """Stop a component that is running under launch.py, by stopping its launcher.

    The launcher forwards the signal to the component and exits without restarting it, then
    removes both pid files itself. Waiting for the launcher to go is therefore waiting for the
    component to have gone too.
    """
    os.kill(launcher_pid, signal.SIGTERM)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not is_pid_alive(launcher_pid):
            break
        time.sleep(0.1)
    else:
        print(f"  {name} (launcher {launcher_pid}): still alive after {timeout:.0f}s — sending SIGKILL")
        try:
            os.kill(launcher_pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        # A SIGKILLed launcher cannot tidy up after itself, and cannot have stopped its child
        # either, so the component is dealt with directly and both files are removed here.
        component_pid = read_pid(run_dir, name)
        if component_pid is not None and is_pid_alive(component_pid):
            try:
                os.kill(component_pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        remove_pid(run_dir, name)

    launcher_pid_path(run_dir, name).unlink(missing_ok=True)
    print(f"  {name} (launcher {launcher_pid}): stopped")


def stop_one(name: str, run_dir: Path, timeout: float = _SHUTDOWN_TIMEOUT) -> None:
    """Stop a single running component by sending SIGTERM, then SIGKILL if needed.

    If no PID file exists the component is assumed to be already stopped.  A
    stale PID file (process no longer alive) is removed without sending any
    signal.  After SIGTERM the function polls until the process exits or the
    timeout elapses, at which point SIGKILL is sent.
    """
    # A supervised component has a launcher in front of it, and killing the component alone
    # would simply have the launcher start it again. Signalling the launcher is what stops
    # the pair: it forwards the signal to the component, waits, and stands down.
    launcher_pid = read_launcher_pid(run_dir, name)
    if launcher_pid is not None and is_pid_alive(launcher_pid):
        stop_supervised(name, run_dir, launcher_pid, timeout)
        return

    pid = read_pid(run_dir, name)
    if pid is None:
        print(f"  {name}: no PID file — skipping")
        return
    if not is_pid_alive(pid):
        print(f"  {name}: not running (stale PID {pid})")
        remove_pid(run_dir, name)
        return

    os.kill(pid, signal.SIGTERM)
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not is_pid_alive(pid):
            break
        time.sleep(0.1)
    else:
        print(f"  {name} (PID {pid}): still alive after {timeout:.0f}s — sending SIGKILL")
        try:
            os.kill(pid, signal.SIGKILL)
        except ProcessLookupError:
            pass

    remove_pid(run_dir, name)
    print(f"  {name} (PID {pid}): stopped")


# ── Prometheus scrape configuration ───────────────────────────────────────────

def discover_scrape_targets(env: dict, install_dir: Path) -> list[tuple[str, str, int]]:
    """Return (component, host, port) for every deployed component with metrics enabled.

    Read out of the deployed configs rather than listed anywhere, because those files are
    what the processes themselves read: a target discovered here is by construction the
    address a process will actually bind. A hand-maintained list in a scrape config would
    be a second copy of the same facts, and the failure mode is silent -- a component added
    without a matching target simply never appears in a dashboard, and nothing complains.

    The component name comes from `metrics.component`, so it matches the label the process
    puts on its own series. Components with metrics disabled, or with no [metrics] section
    at all, are skipped: scraping them would only record `up 0` for ever. So are those of a
    component the environment has switched off, whose config is deployed all the same.
    """
    targets: list[tuple[str, str, int]] = []
    etc_dir = install_dir / "etc"
    if not etc_dir.is_dir():
        return targets

    switched_off = {install_dir / comp["config"] for name, comp in env.get("components", {}).items()
                    if "config" in comp and not environment_components.is_switched_on(env, name)}
    for config_path in sorted(set(etc_dir.rglob("*.toml")) - switched_off):
        try:
            with open(config_path, "rb") as file_handle:
                data = toml_module().load(file_handle)
        except (toml_module().TOMLDecodeError, OSError):
            # credentials.toml and friends are not component configs; a file that will not
            # parse is not this function's problem to report.
            continue
        metrics = data.get("metrics")
        if not isinstance(metrics, dict) or not metrics.get("enabled"):
            continue
        host = metrics.get("listen_host")
        port = metrics.get("listen_port")
        component = metrics.get("component")
        if not host or not port or not component:
            continue
        # A configured port of 0 means "let the operating system choose", so the real port
        # is not knowable from configuration and the process must be asked. Nothing in the
        # deployed venue does this -- it exists for tests -- so it is skipped rather than
        # guessed at.
        if int(port) == 0:
            print(f"  note: {component} uses an ephemeral metrics port — not scraped")
            continue
        targets.append((component, host, int(port)))

    return targets


def write_prometheus_scrape_config(env: dict, install_dir: Path, run_dir: Path) -> Path:
    """Generate the Prometheus scrape config from the deployed venue, and return its path.

    Written into run_dir on every start, so it always describes the venue about to run.
    """
    settings = env.get("prometheus", {})
    scrape_interval = settings.get("scrape_interval", "5s")
    scrape_timeout = settings.get("scrape_timeout", "4s")
    environment_name = settings.get("environment_label", "dev")

    targets = discover_scrape_targets(env, install_dir)
    target_lines = "\n".join(
        f"          - {host}:{port}   # {component}" for component, host, port in targets
    )

    # Jobs for things that are not venue components and so cannot be discovered from the
    # deployed configs -- a machine-metrics exporter, typically. Listed in the env TOML
    # because they are a property of the host rather than of the venue.
    extra_job_blocks = []
    for extra in settings.get("extra_job", []):
        job_name = extra["name"]
        extra_targets = "\n".join(f"          - {target}" for target in extra["targets"])
        comment = extra.get("comment", "")
        comment_line = f"    # {comment}\n" if comment else ""
        extra_job_blocks.append(
            f"\n{comment_line}  - job_name: {job_name}\n"
            f"    static_configs:\n"
            f"      - targets:\n{extra_targets}\n"
        )
    extra_jobs = "".join(extra_job_blocks)

    content = f"""# GENERATED by devenv.py on every start -- do not edit; edits are overwritten.
#
# Targets are discovered from the deployed component configs under
# {install_dir}/etc, which is what those processes themselves read, so this
# cannot drift from the venue it describes.
#
# Every target already carries application, component and scope labels composed by
# MetricKey from its own configuration, so there is deliberately no job-per-component here:
# that would duplicate what the exposition already says and then disagree with it the first
# time something was renamed in only one of the two places. The default `instance` label is
# "host:port", which identifies a process without naming it -- group by `component`.

global:
  scrape_interval: {scrape_interval}
  scrape_timeout: {scrape_timeout}
  # As often as the figures are collected. Prometheus's own default is once a minute, which would raise an alert up to a minute late.
  evaluation_interval: {scrape_interval}
  external_labels:
    environment: {environment_name}

rule_files:
  - {install_dir / "environments" / ALERT_RULES_FILE}

scrape_configs:
  - job_name: pubsub_venue
    static_configs:
      - targets:
{target_lines}
{extra_jobs}"""

    config_path = run_dir / "prometheus.yml"
    config_path.write_text(content, encoding="utf-8")
    extra_count = sum(len(extra["targets"]) for extra in settings.get("extra_job", []))
    print(f"  scrape config: {config_path} ({len(targets)} venue + {extra_count} other target(s))")
    return config_path


# ── Credential export ─────────────────────────────────────────────────────────

def credentials_path(install_dir: Path) -> Path:
    """The credentials file the authentication services read, which export_credentials writes."""
    return install_dir / "etc" / "authentication_service" / "credentials.toml"


def export_credentials(install_dir: Path, env: dict) -> int:
    """Re-export SCRAM credentials from the database to credentials.toml.

    Calls db/export_credentials.py using the database settings from the env
    TOML.  Exits the process if the script fails. Returns how many credentials the
    database query found, as the script reports it, so that a caller can check the
    file holds as many.
    """
    script      = _PROJECT_ROOT / "db" / "export_credentials.py"
    db          = env["db"]
    creds_file  = credentials_path(install_dir)
    result = subprocess.run(
        [sys.executable, str(script),
         "--credentials-file", str(creds_file),
         "--db-host", db["host"],
         "--db-port", str(db["port"]),
         "--db-name", db["name"],
         "--db-user", db["user"]],
        capture_output=True, text=True, check=False,
    )
    if result.returncode != 0:
        print("error: export_credentials.py failed:", file=sys.stderr)
        print(result.stderr.strip(), file=sys.stderr)
        # psql names the host and port it could not reach but not where they came from, which
        # sends the reader looking for a hardcoded default that does not exist. Both are the
        # environment file's, and a refused connection means no server there at all.
        print(f"  connection details are the [db] section of the environment file: "
              f"{db['host']}:{db['port']}/{db['name']} as user {db['user']}",
              file=sys.stderr)
        sys.exit(1)
    found = re.search(r"found (\d+) active credential", result.stdout)
    if found is None:
        sys.exit(f"error: export_credentials.py did not say how many credentials it found; what it said:\n{result.stdout}")
    print(f"  credentials exported: {found.group(1)}")
    return int(found.group(1))


# ── Subcommands ───────────────────────────────────────────────────────────────

def patch_debug_logging(install_dir: Path) -> None:
    """Override applog_level to 'debug' in all deployed C++ component TOML configs."""
    etc_dir = install_dir / "etc"
    for config_file in sorted(etc_dir.glob("*/*.toml")):
        content = config_file.read_text()
        patched = re.sub(r'(applog_level\s*=\s*)"[^"]*"', r'\1"debug"', content)
        if patched != content:
            config_file.write_text(patched)
            print(f"  debug logging enabled: {config_file.relative_to(install_dir)}")


# Matches an unexpanded ${placeholder} (identifier only, mirroring deploy.py), so a
# literal '$' in a value is not mistaken for one.
_UNEXPANDED_PLACEHOLDER = re.compile(r"\$\{[A-Za-z_][A-Za-z0-9_]*\}")


def check_configs_expanded(install_dir: Path) -> None:
    """Abort if any installed config still holds an unexpanded ${placeholder}.

    Starting components against un-expanded configs makes each one crash on parse -- which looks
    like a mysterious total outage ("no ER comes back") rather than a config problem. Fail loudly
    here, naming the offending files and the fix, instead of letting the pipeline die silently.

    Reaching this state means the install tree was laid by `cmake --install` rather than by a
    deployment: the build copies the config TEMPLATES verbatim, and expanding them is a deployment
    step. The fix is therefore to deploy a release, not to expand in place.

    This message used to say "run deploy.py, and re-deploy after every build", which is the
    development shortcut rather than the deployment path -- build, release, deploy, run -- and
    advice that teaches a shortcut is how the shortcut spreads. See docs/bug_list.md, BUG-0011.
    """
    etc_dir = install_dir / "etc"
    offenders: list[tuple[Path, list[str]]] = []
    for toml_path in sorted(etc_dir.rglob("*.toml")):
        try:
            text = toml_path.read_text()
        except OSError:
            continue
        placeholders = sorted(set(_UNEXPANDED_PLACEHOLDER.findall(text)))
        if placeholders:
            offenders.append((toml_path.relative_to(install_dir), placeholders))

    if offenders:
        print("error: installed configs still contain unexpanded ${placeholder}s "
              "-- they have not been deployed:", file=sys.stderr)
        for rel, placeholders in offenders:
            print(f"  {rel}: {', '.join(placeholders)}", file=sys.stderr)
        sys.exit("This install tree was laid by a build, not by a deployment: cmake --install copies "
                 "the templates verbatim and expanding them is a deployment step.\n"
                 "Run scripts/devsetup.sh to build, release and deploy, which is the path these "
                 "components expect. Expanding in place with deploy.py works and skips the release, "
                 "so what runs is then no longer a release anybody can name.")


# ── Durable state, and clearing it deliberately ───────────────────────────────

# The two artefacts a restart inherits, and why they are separate flags.
#
# The open-order region is CURRENT STATE: the orders the matching engine was holding. It is
# what makes a restart resume rather than forget, and it is also what grows without bound in a
# sandbox, because load that places orders and never cancels them leaves every one of them
# resting. A start after more than the limit on automatic recovery, ten seconds, with no engine
# halts trading and cancels every one of them (R-0117); short of that, the count only rises:
# 2,000 one day, 165,000 the next, each start slower than the last.
#
# The write-ahead log is HISTORY. Clearing it discards the record of what the venue did, which
# is a different kind of loss and runs into a retention question this project has deliberately
# not answered. So it is a separate flag, off unless asked for, and never implied by the other.
# Conflating them is how somebody eventually clears the wrong one.
#
# Both read the DEPLOYED configs rather than the environment file, because deploy.py rewrites
# wal_directory when PUBSUB_WAL_ROOT names another device -- so the environment file says where
# the WAL was configured to go and the deployed config says where it actually went.
# Addressed as (section, key) rather than by key name alone. The WAL key is literally
# `directory`, which is far too generic to search for: matching it anywhere would eventually
# find something else and delete it. These are the names in the DEPLOYED config, which differ
# from the environment file -- deploy.py renames order_book_region_path to [order_book]
# region_path and resolves both to absolute paths, so the environment file says where these
# were configured to go and the deployed config says where they actually went.
_REGION = ("order_book", "region_path")
_WAL = ("wal", "directory")


def durable_paths(env: dict, install_dir: Path, section: str, key: str) -> list[Path]:
    """Every path named by [section] key across the deployed component configs."""
    found: list[Path] = []
    for comp in env["components"].values():
        if "config" not in comp:
            continue
        config_path = (install_dir / comp["config"]).resolve()
        if not config_path.is_file():
            continue
        try:
            with config_path.open("rb") as handle:
                config = toml_module().load(handle)
        except (OSError, toml_module().TOMLDecodeError):
            continue
        value = config.get(section, {}).get(key)
        if not value:
            continue
        raw = Path(str(value))
        found.append(raw if raw.is_absolute() else (install_dir / raw).resolve())
    return sorted(set(found))


def deployed_values(env: dict, install_dir: Path, key: str) -> list[Path]:
    """Every path named by `key`, in any table, across the deployed component configs.

    Only for key names specific enough that a match anywhere is the thing meant, unlike the WAL's
    `directory`, which is why that one is addressed by section as well.
    """
    def values_in(table: dict) -> list[str]:
        out = [str(value) for name, value in table.items() if name == key and isinstance(value, str) and value]
        for value in table.values():
            if isinstance(value, dict):
                out += values_in(value)
        return out

    found: list[Path] = []
    for comp in env["components"].values():
        if "config" not in comp:
            continue
        config_path = (install_dir / comp["config"]).resolve()
        if not config_path.is_file():
            continue
        try:
            with config_path.open("rb") as handle:
                config = toml_module().load(handle)
        except (OSError, toml_module().TOMLDecodeError):
            continue
        for value in values_in(config):
            raw = Path(value)
            found.append(raw if raw.is_absolute() else (install_dir / raw).resolve())
    return sorted(set(found))


def lease_records(env: dict, install_dir: Path) -> list[Path]:
    """The lease records and epoch files that belong to the same trading day as the write-ahead logs.

    Each arbiter keeps the promise of its vote in its promise file, and beside it, with
    ".component_statements" added, the statements component leaders have made about whether their
    peers may lead. Each matching engine keeps its epoch in its epoch file, and its promise beside it,
    with ".lease_promise" added. Each records the trading day it was written on, and a component
    started for another day refuses it. The sequencers keep theirs in their write-ahead log
    directories, which are cleared with the logs. The publishers keep none.
    """
    records: list[Path] = []
    for promise_file in deployed_values(env, install_dir, "promise_file"):
        records += [promise_file, Path(f"{promise_file}.component_statements")]
    for epoch_file in deployed_values(env, install_dir, "epoch_state_file"):
        records += [epoch_file, Path(f"{epoch_file}.lease_promise")]
    return records


def drop_copy_numbers_files(env: dict, install_dir: Path) -> list[Path]:
    """The drop copy service's files of numbers, one for each session and trading day, and the files that say a day has
    started, in the directory its deployed configuration names under [numbering] (docs/venue/drop_copy.md)."""
    files: list[Path] = []
    for directory in durable_paths(env, install_dir, "numbering", "directory"):
        if directory.is_dir():
            files += sorted(path for path in directory.iterdir() if path.is_file())
    return files


def clear_drop_copy_numbers_files(env: dict, install_dir: Path) -> None:
    """Removes the drop copy service's files of numbers, saying which.

    The service writes down which topic record each message it sent carried. A fresh write-ahead log numbers the topic's
    records from 1 again, so files kept from before it would have the service take the new records for ones it has already
    sent, and send none of them.
    """
    print("=== clearing the drop copy service's files of numbers ===")
    numbers_files = drop_copy_numbers_files(env, install_dir)
    if not numbers_files:
        print("  none present")
    for path in numbers_files:
        path.unlink()
        print(f"  removed {path}")


def empty_recorder_topic(env: dict, install_dir: Path) -> None:
    """Deletes the events of earlier runs from the order activity recorder's topic, if the environment runs the recorder.

    A fresh write-ahead log numbers its records from 1 again. A recorder that found an earlier run's event on the topic would take
    its number for its own position, and miss the new run's records up to that number (docs/pubsub/oar_external_stream.md, section
    12.1).
    """
    if not env.get("oar", {}).get("enabled", False):
        return
    print("=== emptying the order activity recorder's topic ===")
    try:
        with development_kafka.running(env, install_dir, resolve_paths(env)[2]):
            kafka_administration.empty_topics(env, install_dir)
    except kafka_administration.KafkaError as error:
        sys.exit(f"error: {error}")


def clear_last_states(env: dict) -> None:
    """Removes each component's file of its last trading state, saying which.

    The file outlives a day, to show the next day's start that the day ended in good order; but a development run started again on
    the same day with a fresh write-ahead log is a new day, and a file saying that day's end would have every component exit at once
    (docs/venue/start_and_end_of_day.md, section 4.2, decision 5).
    """
    print("=== clearing components' last-state files ===")
    last_states = sorted(resolve_paths(env)[2].glob("*.last_state"))
    if not last_states:
        print("  none present")
    for path in last_states:
        path.unlink()
        print(f"  removed {path}")


def binary_client_reports_directory(install_dir: Path) -> Path:
    """Where the binary clients the scripts run keep the last report each comp id has received (--last-report-directory)."""
    return install_dir / "run" / "binary_client_reports"


def clear_durable_state(env: dict, install_dir: Path, *, fresh_book: bool, fresh_wal: bool) -> None:
    """Remove the open-order regions and/or write-ahead logs before anything starts.

    Says what it removed, every time. A flag that silently deletes durable state is one nobody
    should trust, and the sizes are worth seeing: a region is preallocated at full size whatever
    it holds, so the file was never going to tell anyone it had filled up.
    """
    if fresh_wal:
        # Before anything is removed, so that nothing is if Kafka cannot be reached.
        empty_recorder_topic(env, install_dir)
    for wanted, (section, key), label in ((fresh_book, _REGION, "open-order region"),
                                          (fresh_wal, _WAL, "write-ahead log")):
        if not wanted:
            continue
        paths = durable_paths(env, install_dir, section, key)
        if not paths:
            print(f"=== clearing {label}: nothing configured ===")
            continue
        print(f"=== clearing {label} ===")
        for path in paths:
            if path.is_dir():
                size = sum(f.stat().st_size for f in path.rglob("*") if f.is_file())
                shutil.rmtree(path)
                print(f"  removed {path} ({size / 1e6:.0f} MB)")
            elif path.exists():
                size = path.stat().st_size
                path.unlink()
                print(f"  removed {path} ({size / 1e6:.0f} MB)")
            else:
                print(f"  {path} (absent already)")
            # A region the engine found damaged at start-up is moved aside with ".unusable" added, and belongs to the
            # same day as the region (docs/venue/start_and_end_of_day.md, section 2.1). The recent reports the engine
            # keeps beside its region, in the file with ".reports" added, go with the region
            # (docs/availability/reports_kept_in_the_region.md).
            for beside in (Path(f"{path}.unusable"), Path(f"{path}.reports")):
                if section == _REGION[0] and beside.exists():
                    size = beside.stat().st_size
                    beside.unlink()
                    print(f"  removed {beside} ({size / 1e6:.0f} MB)")
    # A fresh write-ahead log starts a new trading day, and the epochs start again with it. Records
    # of lease promises and of statements kept from the earlier day would outlive it: an arbiter
    # holding a statement from a higher epoch of that day treats every statement of the new day as
    # older, never echoes one, and so the leader can never act without its follower; and a statement
    # that an instance may not lead keeps it from leading. scripts/ha_test.py clears the same records
    # before each scenario, in clear_lease_promise_records.
    if fresh_wal:
        print("=== clearing lease promise records, arbiters' statements and matching engines' epochs ===")
        for path in lease_records(env, install_dir):
            if path.exists():
                path.unlink()
                print(f"  removed {path}")
            else:
                print(f"  {path} (absent already)")
        clear_drop_copy_numbers_files(env, install_dir)
        clear_last_states(env)
        # Their numbers belong to the write-ahead log just removed. Given to a venue with a new one on the same trading
        # day, they would leave out the reports up to them.
        shutil.rmtree(binary_client_reports_directory(install_dir), ignore_errors=True)


def clear_state_for_a_run(install_dir: Path) -> None:
    """Remove everything an earlier run left that the venue reads when it starts: the write-ahead logs,
    the open-order regions, and the lease promise records and arbiters' statements.

    For a script that starts the venue itself, such as perf_run.py and callgrind_run.py, before it
    starts anything. A run that starts on what the run before it left is not an experiment: a follower
    whose WAL is ahead takes the lead, or a leader cannot trade without its follower, and the result
    depends on which run came before. Refuses, by exiting, while any process of this install is still
    running, since a running component may have the files open or mapped.
    """
    running = subprocess.run(["pgrep", "-f", "--", f"{install_dir}/bin/"], capture_output=True, text=True, check=False)
    others = [line for line in running.stdout.split() if line.strip() and int(line) != os.getpid()]
    if others:
        sys.exit(f"error: processes of {install_dir} are still running (pids {', '.join(others)}); stop them before clearing "
                 "what earlier runs left")
    clear_durable_state(load_env(_DEFAULT_ENV_FILE), install_dir, fresh_book=True, fresh_wal=True)


def cmd_start(
    env: dict, ha_enabled: bool, delay: float, debug: bool = False,
    component: str | None = None, *, with_prometheus: bool = True, supervised: bool = False,
    fresh_book: bool = False, fresh_wal: bool = False, trading_day: int | None = None, start_day: bool = True,
) -> None:
    """Implement the 'start' subcommand: export credentials then start all components.

    Components are started in the order listed in startup_order.components,
    with ha_only components skipped when ha_enabled is False.  When component
    is given, only that single component is started and the full-stack preamble
    (CPU registry reset, credential export) is skipped.

    Components marked metrics_only are skipped when with_prometheus is False.  They are the
    observability sidecars rather than part of the venue, so a host that has no Prometheus
    -- or simply does not want one -- starts the venue exactly as before.
    """
    install_dir, log_dir, run_dir = resolve_paths(env)
    run_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    # Refuse to start against un-deployed (still-templated) configs -- see the function
    # docstring. Guards both the full-stack and single-component paths.
    check_configs_expanded(install_dir)
    # Before anything is started, so nothing has the region mapped when it is removed.
    if fresh_book or fresh_wal:
        clear_durable_state(env, install_dir, fresh_book=fresh_book, fresh_wal=fresh_wal)
    # Say so when the venue about to start was not built from this tree. Reported at start rather
    # than at deploy because this is the moment somebody begins trusting what is running, and it
    # only warns: running an older release on purpose is legitimate. See BUG-0015.
    if deployment_freshness is not None:
        deployment_freshness.report(install_dir)
    # Said once per crash, never repeated, because the backtrace is written to disk before the
    # message is printed. A warning that repeated on every start would be ignored within a day,
    # and a venue is started many times a day. See BUG-0057.
    if crash_reports is not None:
        crash_reports.report(install_dir)

    if component is not None:
        if component not in env["components"]:
            sys.exit(f"error: unknown component '{component}'")
        print(f"=== starting {component} ===")
        comp = env["components"][component]
        # Starting the scraper on its own still needs a scrape config, and regenerating it
        # picks up whatever has been deployed since -- which is the usual reason for
        # restarting it by itself.
        if comp.get("metrics_only", False):
            write_prometheus_scrape_config(env, install_dir, run_dir)
        start_one(component, comp, install_dir, log_dir, run_dir, delay=delay, debug=debug, supervised=supervised, env=env)
        return

    print("=== exporting credentials ===")
    export_credentials(install_dir, env)
    print()

    if debug:
        print("=== enabling debug logging ===")
        patch_debug_logging(install_dir)
        print()

    day = choose_trading_day(run_dir, trading_day, fresh_wal)
    start_components(env, ha_enabled, delay, day, debug=debug, with_prometheus=with_prometheus, supervised=supervised)
    if start_day:
        print()
        start_the_trading_day(install_dir, day)


def start_components(
    env: dict, ha_enabled: bool, delay: float, trading_day: int, *, debug: bool = False, with_prometheus: bool = True,
    supervised: bool = False,
) -> None:
    """Start every component, in the order the environment file gives, for trading_day.

    Removes the register of processor cores in use first, writes the Prometheus scrape configuration when the scraper
    is to be started, and records trading_day in [run_dir]/trading_day, from which each component is given the day on
    its command line and its log files are named. Used by cmd_start and by scripts/trading_day.py.
    """
    install_dir, log_dir, run_dir = resolve_paths(env)
    run_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)
    order = startup_order(env, ha_enabled)

    # CPU registry lives under install_dir/run/ (same location that deploy.py
    # configures in the component TOMLs).  Remove the stale file on every start
    # so the first process recreates it from scratch; without this, corrupt or
    # zero-filled entries from a previous run fill the table and every process
    # independently claims the same CPUs.
    cpu_run_dir = install_dir / "run"
    cpu_run_dir.mkdir(parents=True, exist_ok=True)
    for stale in (cpu_run_dir / "pubsub_cpu_registry", cpu_run_dir / "pubsub_cpu_registry.lock"):
        if stale.exists():
            stale.unlink()
            print(f"removed stale {stale.name}")

    if not with_prometheus:
        order = [name for name in order if not env["components"][name].get("metrics_only", False)]
    elif any(env["components"][name].get("metrics_only", False) for name in order):
        # Generated before anything starts, so the scrape config describes this venue. It
        # reads the deployed configs, not the running processes, so the ordering does not
        # matter -- and a target that is not up yet simply reads `up 0` until it is.
        print("=== generating prometheus scrape config ===")
        write_prometheus_scrape_config(env, install_dir, run_dir)
        print()

    (run_dir / _TRADING_DAY_FILE).write_text(f"{trading_day}\n", encoding="utf-8")

    print(f"=== starting components for trading day {trading_day} ===")
    for name in order:
        comp = env["components"][name]
        if comp.get("waits_for_schema_registry", False):
            wait_for_schema_registry(env, install_dir)
        start_one(name, comp, install_dir, log_dir, run_dir, delay=delay, debug=debug, supervised=supervised, env=env)
    print()
    print(f"all components started.  logs → {log_dir}/")


def wait_for_schema_registry(env: dict, install_dir: Path) -> None:
    """Waits until the development environment's schema registry can answer, if it runs one, so that the order activity recorder can check
    its schema as it starts. The recorder does not need the registry in order to publish, so it is started even if the registry never
    becomes ready."""
    if "schema_registry" not in env:
        return
    print("  waiting for the schema registry")
    try:
        schema_registry.SchemaRegistry(env, install_dir).wait_until_ready()
    except kafka_administration.KafkaError as error:
        print(f"  warning: {error}")


def cmd_stop(env: dict) -> None:
    """Implement the 'stop' subcommand: stop all components in reverse startup order.

    Every component with a PID file is stopped regardless of whether HA is
    enabled, so a partially-started HA environment is fully cleaned up.
    """
    _, _, run_dir = resolve_paths(env)
    order = list(reversed(env["startup_order"]["components"]))
    print("=== stopping components ===")
    for name in order:
        stop_one(name, run_dir)


def cmd_status(env: dict) -> None:
    """Implement the 'status' subcommand: print running/stopped status for every component."""
    _, _, run_dir = resolve_paths(env)
    all_components = env["startup_order"]["components"]
    print(f"  {'component':<38}  {'PID':<8}  status")
    print(f"  {'-'*38}  {'-'*8}  ------")
    for name in all_components:
        comp    = env["components"][name]
        ha_tag  = " [ha]" if comp.get("ha_only") else ""
        label   = name + ha_tag
        pid     = read_pid(run_dir, name)
        if pid is None:
            print(f"  {label:<38}  {'—':<8}  stopped")
        elif is_pid_alive(pid):
            print(f"  {label:<38}  {pid:<8}  running")
        else:
            print(f"  {label:<38}  {pid:<8}  dead (stale PID)")


def cmd_restart(
    env: dict, ha_enabled: bool, delay: float, component: str | None, debug: bool = False,
    *, with_prometheus: bool = True, supervised: bool = False, start_day: bool = True,
) -> None:
    """Implement the 'restart' subcommand: stop and restart all or one named component.

    When component is None every component is stopped then started via cmd_stop
    and cmd_start.  When a single component name is given only that component is
    cycled; credentials are re-exported first if the component name contains
    'authentication_service' so that any database changes are picked up.
    """
    install_dir, log_dir, run_dir = resolve_paths(env)
    run_dir.mkdir(parents=True, exist_ok=True)
    log_dir.mkdir(parents=True, exist_ok=True)

    # A single-component restart starts start_one directly (below), bypassing cmd_start,
    # so guard the still-templated-config case here too (the full restart re-checks via
    # cmd_start, which is a cheap no-op).
    check_configs_expanded(install_dir)
    # Say so when the venue about to start was not built from this tree. Reported at start rather
    # than at deploy because this is the moment somebody begins trusting what is running, and it
    # only warns: running an older release on purpose is legitimate. See BUG-0015.
    if deployment_freshness is not None:
        deployment_freshness.report(install_dir)
    # Said once per crash, never repeated, because the backtrace is written to disk before the
    # message is printed. A warning that repeated on every start would be ignored within a day,
    # and a venue is started many times a day. See BUG-0057.
    if crash_reports is not None:
        crash_reports.report(install_dir)

    if component is not None:
        if component not in env["components"]:
            sys.exit(f"error: unknown component '{component}'")
        print(f"=== restarting {component} ===")
        stop_one(component, run_dir)
        if "authentication_service" in component:
            print("=== re-exporting credentials ===")
            export_credentials(install_dir, env)
            print()
        comp = env["components"][component]
        if comp.get("metrics_only", False):
            write_prometheus_scrape_config(env, install_dir, run_dir)
        start_one(component, comp, install_dir, log_dir, run_dir, delay=delay, debug=debug, supervised=supervised, env=env)
    else:
        cmd_stop(env)
        print()
        cmd_start(env, ha_enabled, delay, debug=debug, with_prometheus=with_prometheus, supervised=supervised, start_day=start_day)


# ── Entry point ───────────────────────────────────────────────────────────────

def _add_shared_options(target, *, suppress_defaults: bool) -> None:
    """Add the options that must work on either side of the subcommand.

    Defined once and attached twice: to the top-level parser, and to every subcommand through a
    parent parser. `--db-port` was global-only, so `devenv.py start --db-port 5433` failed with
    "unrecognized arguments" and `devenv.py start --help` listed only `[-h] [name]` -- a flag that
    exists, is documented in its own help text as the counterpart to deploy.py's, and is invisible
    from the one place somebody needs it. On the host that found this, the environment file was
    edited instead, which is a change that then has to be un-picked. See docs/bug_list.md,
    BUG-0041.

    suppress_defaults is what makes attaching it twice safe. A subcommand copy with an ordinary
    default would overwrite the value the top-level parser had already stored, so
    `--db-port 5433 start` would silently become None again. argparse.SUPPRESS leaves the
    attribute alone when the option is absent, so whichever side supplies it wins and neither
    erases the other.

    Deliberately only these two. Every global option could be attached this way, and most of them
    read oddly after a subcommand; these are the two a person types at the point of use.
    """
    def default(value):
        return argparse.SUPPRESS if suppress_defaults else value

    target.add_argument(
        "--env", type=Path, default=default(_DEFAULT_ENV_FILE), metavar="PATH",
        help=f"environment TOML file (default: {_DEFAULT_ENV_FILE})",
    )
    target.add_argument(
        "--db-port", type=int, default=default(None), metavar="PORT",
        help="PostgreSQL port, overriding the [db] section of the environment file. Used when "
             "re-exporting credentials before the auth service starts, and matching deploy.py's "
             "flag of the same name so a host with a non-default cluster names it the same way "
             "at deploy time and at start time. Accepted before or after the subcommand.",
    )


def parse_args() -> argparse.Namespace:
    """Parse and return command-line arguments."""
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    _add_shared_options(parser, suppress_defaults=False)
    parser.add_argument(
        "--no-ha", action="store_true",
        help="skip components marked ha_only = true; refused unless [ha] enabled is already false",
    )
    parser.add_argument(
        "--debug", action="store_true",
        help="override applog_level to 'debug' in all C++ component configs before starting",
    )
    parser.add_argument(
        "--supervised", action="store_true",
        help="start each component under scripts/launch.py, which restarts it if it dies. "
             "Off by default: a component started without it behaves identically, which is "
             "what keeps the launcher optional",
    )
    parser.add_argument(
        "--fresh-book", action="store_true",
        help="delete the matching engines' open-order regions before starting, so the venue comes up "
             "holding no orders. A sandbox driven by load that never cancels accumulates them without "
             "limit, and a start after more than ten seconds without an engine halts and cancels them all (R-0117). "
             "Discards current state; leaves the write-ahead log alone",
    )
    parser.add_argument(
        "--fresh-wal", action="store_true",
        help="delete the write-ahead logs before starting, and with them the records of lease promises and "
             "the arbiters' records of leaders' statements, which belong to the same trading day. Separate from "
             "--fresh-book and never implied by it: this discards the record of what the venue did, not merely "
             "what it was holding",
    )
    parser.add_argument(
        "--no-prometheus", action="store_true",
        help="skip components marked metrics_only = true (the Prometheus scraper). "
             "The venue itself still exposes its metrics endpoints; nothing collects them",
    )
    parser.add_argument(
        "--trading-day", type=int, default=None, metavar="YYYYMMDD",
        help="the trading day to start; by default the day the last start recorded, or today's date when --fresh-wal "
             "starts a new WAL or none was recorded",
    )
    parser.add_argument(
        "--no-start-day", action="store_true",
        help="start the components but do not ask for the start of day, so that every member's command is refused",
    )
    parser.add_argument(
        "--delay", type=float, default=_STARTUP_DELAY, metavar="SECONDS",
        help=f"seconds between component starts (default: {_STARTUP_DELAY})",
    )

    # Attached to every subcommand as well as to the parser above, so the options appear in
    # `devenv.py <subcommand> --help` and work in the position a person naturally types them.
    shared = argparse.ArgumentParser(add_help=False)
    _add_shared_options(shared, suppress_defaults=True)

    subparsers = parser.add_subparsers(dest="subcommand", metavar="subcommand")
    subparsers.required = True

    start_parser = subparsers.add_parser("start", parents=[shared],
                                         help="start all components, or one named component")
    start_parser.add_argument(
        "component", nargs="?", default=None, metavar="name",
        help="component to start (omit to start everything)",
    )
    subparsers.add_parser("stop",   parents=[shared], help="stop all running components")
    subparsers.add_parser("status", parents=[shared], help="show component status")

    restart_parser = subparsers.add_parser(
        "restart", parents=[shared], help="stop and re-start all components, or one named component",
    )
    restart_parser.add_argument(
        "component", nargs="?", default=None, metavar="name",
        help="component to restart (omit to restart everything)",
    )

    return parser.parse_args()


def main() -> None:
    """Entry point: load the env TOML, resolve the HA flag, dispatch to the requested subcommand."""
    sys.stdout.reconfigure(line_buffering=True)
    args = parse_args()

    env_path = args.env.resolve() if args.env.is_absolute() else (_PROJECT_ROOT / args.env).resolve()
    if not env_path.is_file():
        sys.exit(f"error: env file not found: {env_path}")
    env = load_env(env_path)
    if args.db_port is not None:
        env["db"]["port"] = args.db_port

    ha_from_toml = env.get("ha", {}).get("enabled", True)

    # --no-ha skips launching ha_only components. It does NOT change what was deployed, and until
    # 2026-08-28 nothing noticed the difference: the flag suppressed the arbiters while every
    # deployed config still said high availability was on, so the sequencer waited for an arbiter
    # that would never exist, never became leader, and forwarded no orders at all -- while
    # acknowledging every member and logging nothing wrong. See docs/bug_list.md, BUG-0061.
    #
    # The flag keeps its meaning and loses the ability to disagree. To run without high
    # availability, say so where every component reads it.
    if args.no_ha and ha_from_toml:
        sys.exit(
            f"error: --no-ha would skip the high-availability components, but {env_path} has\n"
            "       [ha] enabled = true, so the deployed configs expect them. The sequencer would\n"
            "       wait for an arbiter that is never started and forward no orders.\n"
            "\n"
            "       Set [ha] enabled = false in the environment file and re-run deploy.py, which\n"
            "       makes every component agree. --no-ha is then unnecessary but harmless."
        )

    ha_enabled = ha_from_toml

    with_prometheus = not args.no_prometheus

    if args.subcommand == "start":
        cmd_start(env, ha_enabled, args.delay, debug=args.debug, component=args.component, supervised=args.supervised,
                  with_prometheus=with_prometheus, fresh_book=args.fresh_book, fresh_wal=args.fresh_wal, trading_day=args.trading_day,
                  start_day=not args.no_start_day)
    elif args.subcommand == "stop":
        cmd_stop(env)
    elif args.subcommand == "status":
        cmd_status(env)
    elif args.subcommand == "restart":
        cmd_restart(env, ha_enabled, args.delay, args.component, debug=args.debug, supervised=args.supervised,
                    with_prometheus=with_prometheus, start_day=not args.no_start_day)


if __name__ == "__main__":
    main()
