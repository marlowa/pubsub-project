#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
release.py — assemble a versioned deployment artefact from the build tree.

The artefact is a .tar.gz whose top-level directory mirrors the install tree
and can be handed directly to deploy.py:

  bin/            application binaries (derived from the env TOML;
                  test/bench binaries are excluded)
  lib/            libpubsub_itc_fw.so; admin-service.jar if present;
                  python/ with pdu_framing.py and venue_messages.py, which
                  operator_halt.py and trading_phase.py need
  etc/            component config templates
                  (credentials.toml, *.crt, *.key excluded — generated at
                   deploy time)
  db/             Liquibase changelog, JDBC driver, create_db.py,
                  export_credentials.py
  environments/   env TOML files (dev.toml, prod.toml, …), and the alerts for Prometheus
  devenv.py       sandbox management script
  deploy.py       deployment script (included if present)
  operator_halt.py  an operator's tool to halt trading or lift a halt
  operator_firm_share.py  an operator's tool to change one firm's share of new orders for the day
  trading_phase.py  an operator's tool to start the trading day and move it from one phase to the next
  trading_day.py  the procedures that start and end a trading day
  launch.py       the launcher devenv.py --supervised starts each component under, which restarts it if it dies
  operator_requests.py  what the operator's tools and devenv.py share for asking the sequencers
  cpu_layout.py   how deploy.py chooses the cores each component runs on
  target_platform.py  how devenv.py, deploy.py and the operator's tools name the
                  directories of a copy of the venue inside the project tree
  release.json    version, git hash, build timestamp

Artefact name:  pubsub-<version>-<git-short-hash>-<mode>.tar.gz
                pubsub-<version>-<git-short-hash>-<mode>-<sanitizer>.tar.gz
                pubsub-<version>-<mode>.tar.gz  (with --no-git-hash)

A build for a platform other than the development host appends its tag, so a
Rocky/RHEL8 artefact is pubsub-<version>-<hash>-<mode>-rocky8.tar.gz. The name has to
carry it: a release tree is not portable between the two, and the release directory is
shared with the Rocky container through a bind mount, so both land side by side.

Usage:
  ./release.py [options]
"""

from __future__ import annotations
import argparse
import datetime
import json
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

import environment_file
import target_platform

_SCRIPT_DIR       = Path(__file__).resolve().parent
# The tree above scripts/. Sibling scripts are reached through the script directory;
# everything the project owns -- environments/, db/, installed/ -- hangs off here.
_PROJECT_ROOT     = _SCRIPT_DIR.parent


def _default_install_dir() -> Path:
    """The staging directory build.py would have installed into on this platform.

    build.py names the staging directory by target platform, so a Rocky or Red Hat 8 build stages to installed-rocky8/
    or installed-rhel8/ rather than installed/, and gcc 8.5 binaries cannot overwrite the development host's.
    release.py has to name the same directory, or it looks in the wrong place and reports the install directory as
    missing. Both take the name from target_platform.py, so it is defined once.
    """
    return target_platform.environment_path(_PROJECT_ROOT, "installed")


_DEFAULT_INSTALL  = _default_install_dir()
_DEFAULT_ENV_FILE = _PROJECT_ROOT / "environments" / "dev.toml"
_DEFAULT_OUTPUT   = _PROJECT_ROOT / "release"
_CMAKE_LISTS      = _PROJECT_ROOT / "CMakeLists.txt"

# Files under etc/ that are generated at deploy/start time and must not be
# bundled into the release artefact.
_ETC_EXCLUDE_NAMES = {"credentials.toml"}
_ETC_EXCLUDE_SUFFIXES = {".crt", ".key", ".pem", ".tmp"}


# ── Helpers ───────────────────────────────────────────────────────────────────

def so_lib_dir(install_dir: Path) -> Path:
    """Return the directory where CMake installed the C++ shared library, and the generated Python modules beside it.

    GNUInstallDirs uses lib64 on RHEL/Rocky/CentOS 8 for 64-bit builds;
    everywhere else it uses lib.
    """
    for candidate in (install_dir / "lib64", install_dir / "lib"):
        if (candidate / "libpubsub_itc_fw.so").is_file():
            return candidate
    return install_dir / "lib"  # fallback; missing .so caught in stage_lib


# ── Version helpers ───────────────────────────────────────────────────────────

def read_cmake_version(cmake_lists: Path) -> str:
    """Extract the VERSION field from the top-level project() call."""
    text = cmake_lists.read_text(encoding="utf-8")
    match = re.search(r"project\s*\([^)]*\bVERSION\s+(\S+)", text, re.DOTALL)
    if not match:
        sys.exit(f"error: could not find VERSION in {cmake_lists}")
    return match.group(1)


def git_short_hash() -> str | None:
    """Return the short git commit hash, or None if unavailable."""
    try:
        result = subprocess.run(
            ["git", "rev-parse", "--short", "HEAD"],
            capture_output=True, text=True, check=True,
            cwd=str(_PROJECT_ROOT),
        )
        return result.stdout.strip()
    except (subprocess.CalledProcessError, FileNotFoundError):
        return None


# ── Deployment manifest from env TOML ─────────────────────────────────────────

def deployment_binaries(env: dict) -> set[str]:
    """Return the set of binary filenames needed for deployment (e.g. 'sequencer')."""
    names = set()
    for component_name in env["startup_order"]["components"]:
        comp = env["components"][component_name]
        if "binary" in comp:
            names.add(Path(comp["binary"]).name)
    return names


def deployment_jar_paths(env: dict) -> set[str]:
    """Return the set of jar paths relative to install_dir (e.g. 'lib/admin-service.jar')."""
    paths = set()
    for component_name in env["startup_order"]["components"]:
        comp = env["components"][component_name]
        if "jar" in comp:
            paths.add(comp["jar"])
    # The order event checker is run by hand or by a test, and not started with the venue, so it is not a component.
    if "order_event_checker" in env:
        paths.add(env["order_event_checker"]["jar"])
    return paths


# ── Staging helpers ───────────────────────────────────────────────────────────

def stage_bin(install_dir: Path, stage: Path, binaries: set[str]) -> None:
    """Copies each of @p binaries from the install directory into the release, stopping if one is missing, and lists what
    it took and what it left out."""
    stage_bin_dir = stage / "bin"
    stage_bin_dir.mkdir()
    source_bin_dir = install_dir / "bin"
    included = []
    skipped = []
    for binary_name in sorted(binaries):
        source = source_bin_dir / binary_name
        if not source.is_file():
            sys.exit(f"error: deployment binary not found: {source}")
        shutil.copy2(source, stage_bin_dir / binary_name)
        included.append(binary_name)
    for path in sorted(source_bin_dir.iterdir()):
        if path.name not in binaries:
            skipped.append(path.name)
    print(f"  bin/  included: {', '.join(included)}")
    if skipped:
        print(f"        skipped:  {', '.join(skipped)}")


def stage_lib(install_dir: Path, stage: Path, jar_paths: set[str]) -> None:
    """Copies the framework's shared library, the generated Python modules and the Java jars @p jar_paths into the
    release's lib directory, stopping if the shared library is missing."""
    stage_lib_dir = stage / "lib"
    stage_lib_dir.mkdir()

    shared_lib = so_lib_dir(install_dir) / "libpubsub_itc_fw.so"
    if not shared_lib.is_file():
        sys.exit(f"error: shared library not found: {shared_lib}")
    shutil.copy2(shared_lib, stage_lib_dir / shared_lib.name)
    print(f"  lib/  {shared_lib.name}")

    # The Python an operator's tool needs: operator_halt.py halts trading, or lifts a halt, with the generated
    # messages and the PDU framing (docs/availability/voided_commands.md, section 6.2).
    stage_python_dir = stage_lib_dir / "python"
    stage_python_dir.mkdir()
    # CMake installs them into lib/python beside the shared library, which is lib64 on Rocky and Red Hat 8, so they are
    # found where the library was found. The release always calls the directory lib, whatever the staging tree called it.
    for module_name in ("pdu_framing.py", "venue_messages.py"):
        source = so_lib_dir(install_dir) / "python" / module_name
        if not source.is_file():
            sys.exit(f"error: generated Python module not found: {source}")
        shutil.copy2(source, stage_python_dir / module_name)
        print(f"  lib/python/  {module_name}")

    for jar_relative in sorted(jar_paths):
        source = install_dir / jar_relative
        if source.is_file():
            shutil.copy2(source, stage_lib_dir / source.name)
            print(f"        {source.name}")
        else:
            print(f"        {source.name}  (not found — skipping)")


def stage_etc(stage: Path) -> None:
    """Copy config templates from applications/ into etc/ in the staging tree.

    Source layout:  applications/<component>/<name>.toml
    Staged layout:  etc/<component>/<name>.toml

    Only .toml files are copied; C++ sources, CMakeLists, and generated files
    (credentials.toml) are excluded.
    """
    source_apps   = _PROJECT_ROOT / "applications"
    stage_etc_dir = stage / "etc"
    stage_etc_dir.mkdir()
    copied  = 0
    skipped = 0
    for toml_path in sorted(source_apps.rglob("*.toml")):
        if toml_path.name in _ETC_EXCLUDE_NAMES:
            skipped += 1
            continue
        component_dir = toml_path.parent.name
        destination   = stage_etc_dir / component_dir / toml_path.name
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(toml_path, destination)
        copied += 1
    print(f"  etc/  {copied} template(s) staged, {skipped} excluded (credentials)")


def stage_java_configs(stage: Path) -> None:
    """Copy Java service config directories into etc/ in the staging tree.

    Source layout:  java/<service-name>/config/<files>
    Staged layout:  etc/<service_name>/config/<files>
                    (hyphens in the directory name are replaced with underscores)

    All files found under each config/ directory are copied verbatim; no
    exclusion or template substitution is applied.
    """
    java_dir      = _PROJECT_ROOT / "java"
    stage_etc_dir = stage / "etc"
    copied = 0
    for service_dir in sorted(java_dir.iterdir()):
        config_src = service_dir / "config"
        if not config_src.is_dir():
            continue
        component_name = service_dir.name.replace("-", "_")
        config_dst = stage_etc_dir / component_name / "config"
        config_dst.mkdir(parents=True, exist_ok=True)
        for src_file in sorted(config_src.iterdir()):
            if src_file.is_file():
                shutil.copy2(src_file, config_dst / src_file.name)
                copied += 1
    print(f"  etc/  {copied} Java config file(s) staged")


def stage_db(stage: Path) -> None:
    """Copies the database scripts and changelogs into the release, without Python's compiled files."""
    source_db = _PROJECT_ROOT / "db"
    stage_db_dir = stage / "db"
    shutil.copytree(
        source_db, stage_db_dir,
        ignore=shutil.ignore_patterns("__pycache__", "*.pyc", "*.pyo"),
    )
    count = sum(1 for _ in stage_db_dir.rglob("*") if _.is_file())
    print(f"  db/   {count} file(s)")


def stage_environments(stage: Path) -> None:
    """Copies the environment files into the release, when the directory exists."""
    source_env_dir = _PROJECT_ROOT / "environments"
    if not source_env_dir.is_dir():
        print("  environments/  (directory not found — skipping)")
        return
    stage_env_dir = stage / "environments"
    stage_env_dir.mkdir()
    count = 0
    for toml_file in sorted(source_env_dir.glob("*.toml")):
        shutil.copy2(toml_file, stage_env_dir / toml_file.name)
        count += 1
    # The alerts Prometheus raises about the venue, which devenv.py names in the configuration it writes for Prometheus.
    shutil.copy2(source_env_dir / "alert_rules.yml", stage_env_dir)
    count += 1
    print(f"  environments/  {count} file(s)")
    # The trading day's schedules: the times at which the venue enters each phase, in its local time. Kept apart from the
    # environment files, which every *.toml directly in environments/ is taken to be.
    source_schedules = source_env_dir / "schedules"
    if source_schedules.is_dir():
        stage_schedules = stage_env_dir / "schedules"
        stage_schedules.mkdir()
        schedules = 0
        for toml_file in sorted(source_schedules.glob("*.toml")):
            shutil.copy2(toml_file, stage_schedules / toml_file.name)
            schedules += 1
        print(f"  environments/schedules/  {schedules} file(s)")


def stage_schemas(install_dir: Path, stage: Path) -> None:
    """Copies into schemas/ in the staging tree what consumers need in order to read what the venue publishes outside itself, and what
    deploy.py registers with the schema registry: every schema that has been released, the schema of each message this build writes, with
    the list of the topics, and the DSL files that declare them (docs/pubsub/oar_external_stream.md, section 6.4)."""
    declared = install_dir / "schemas" / "declared"
    if not (declared / "external_topics.toml").is_file():
        sys.exit(f"error: {declared} does not hold the schemas of the external topics: build the project first")
    shutil.copytree(declared, stage / "schemas" / "declared")
    released = _PROJECT_ROOT / "schemas" / "released"
    if released.is_dir():
        shutil.copytree(released, stage / "schemas" / "released")
    shutil.copy2(_PROJECT_ROOT / "applications" / "order_activity_recorder" / "order_events.dsl", stage / "schemas")
    print(f"  schemas/  {len(list((stage / 'schemas').rglob('*.avsc')))} schema(s)")


def stage_scripts(stage: Path) -> None:
    """Copies into the release every script it ships, and each module of this project that one of them imports."""
    # Every script a release ships, and every module of this project that one of them imports: deploy.py imports
    # cpu_layout and target_platform; devenv.py and the operator's tools import operator_requests and target_platform; both
    # import development_kafka, development_schema_registry and schema_registry, which import certificates, development_servers,
    # environment_components and kafka_administration; and launch.py,
    # which devenv.py --supervised starts from its own directory, imports devenv and trading_day.
    scripts = ["devenv.py", "deploy.py", "launch.py", "operator_halt.py", "operator_firm_share.py", "trading_phase.py", "trading_day.py",
               "operator_requests.py", "cpu_layout.py", "target_platform.py", "toml_parser.py", "certificates.py", "environment_components.py",
               "kafka_administration.py", "development_kafka.py", "development_servers.py", "development_schema_registry.py", "schema_registry.py"]
    for script_name in scripts:
        source = _SCRIPT_DIR / script_name
        if source.is_file():
            shutil.copy2(source, stage / script_name)
            print(f"  {script_name}")
        else:
            print(f"  {script_name}  (not found — skipping)")


def write_release_json(
    stage: Path, version: str, git_hash: str | None, install_dir: Path,
) -> None:
    """Writes release.json into the release: its version, the commit it was built from, when, and from where."""
    payload = {
        "version":    version,
        "git_hash":   git_hash or "unknown",
        "built_at":   datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "install_dir": str(install_dir),
    }
    (stage / "release.json").write_text(
        json.dumps(payload, indent=2) + "\n", encoding="utf-8",
    )
    print(f"  release.json  (version={version}, git={git_hash or 'unknown'})")


# ── Tarball creation ──────────────────────────────────────────────────────────

def create_tarball(stage: Path, output_dir: Path, artefact_name: str) -> Path:
    """Packs the staged release into @p output_dir as @p artefact_name.tar.gz, and returns its path."""
    output_dir.mkdir(parents=True, exist_ok=True)
    tarball_path = output_dir / f"{artefact_name}.tar.gz"
    with tarfile.open(tarball_path, "w:gz") as tar:
        tar.add(stage, arcname=artefact_name)
    return tarball_path


# ── Entry point ───────────────────────────────────────────────────────────────

def parse_args() -> argparse.Namespace:
    """The command line, as parsed."""
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "--install-dir", type=Path, default=_DEFAULT_INSTALL, metavar="PATH",
        help=f"cmake staging directory written by build.py (default: {_DEFAULT_INSTALL})",
    )
    parser.add_argument(
        "--env", type=Path, default=_DEFAULT_ENV_FILE, metavar="PATH",
        help=f"env TOML used to identify deployment binaries "
             f"(default: {_DEFAULT_ENV_FILE})",
    )
    parser.add_argument(
        "--version", default=None, metavar="VERSION",
        help="override version string (default: read from CMakeLists.txt)",
    )
    parser.add_argument(
        "--output-dir", type=Path, default=_DEFAULT_OUTPUT, metavar="PATH",
        help=f"directory to write the tarball (default: {_DEFAULT_OUTPUT})",
    )
    parser.add_argument(
        "--no-git-hash", action="store_true",
        help="omit the git short hash from the artefact name",
    )
    parser.add_argument(
        "--mode", choices=["release", "debug"], default="release",
        help="build mode to encode in the artefact name (default: release)",
    )
    parser.add_argument(
        "--sanitizer", choices=["none", "asan", "tsan", "valgrind"], default="none",
        help="sanitizer used in the build (default: none)",
    )
    return parser.parse_args()


def main() -> None:
    """Stages the release from the install directory and packs it as a tarball, stopping if anything it must ship is
    missing."""
    args = parse_args()

    install_dir = args.install_dir.resolve()
    if not install_dir.is_dir():
        sys.exit(f"error: install dir not found: {install_dir}")

    env_path = args.env.resolve() if args.env.is_absolute() else (_PROJECT_ROOT / args.env).resolve()
    if not env_path.is_file():
        sys.exit(f"error: env file not found: {env_path}")
    env = environment_file.read_environment(env_path).settings

    version  = args.version or read_cmake_version(_CMAKE_LISTS)
    git_hash = None if args.no_git_hash else git_short_hash()
    if git_hash is None and not args.no_git_hash:
        print("warning: git hash unavailable — omitting from artefact name",
              file=sys.stderr)

    artefact_name = f"pubsub-{version}-{git_hash}" if git_hash else f"pubsub-{version}"
    artefact_name += f"-{args.mode}"
    if args.sanitizer != "none":
        artefact_name += f"-{args.sanitizer}"
    # Last, so the platform reads as the outermost qualifier and the name sorts with
    # its own platform's builds. Empty on the dev host, which keeps its names as they
    # were; only a cross-compiled artefact is qualified.
    artefact_name += target_platform.platform_suffix()

    binaries = deployment_binaries(env)
    jar_paths = deployment_jar_paths(env)

    print("=== release.py ===")
    print(f"  version      : {version}")
    print(f"  git hash     : {git_hash or '(omitted)'}")
    print(f"  artefact     : {artefact_name}.tar.gz")
    print(f"  install dir  : {install_dir}")
    print(f"  output dir   : {args.output_dir.resolve()}")
    print()

    # In tmp/ under the directory the script is run from, not the shared /tmp: nothing the project
    # runs writes to a machine-wide directory.
    scratch_root = Path.cwd() / "tmp"
    scratch_root.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="pubsub-release-", dir=scratch_root) as temp_dir:
        stage = Path(temp_dir) / artefact_name

        print("=== staging ===")
        stage.mkdir()
        write_release_json(stage, version, git_hash, install_dir)
        stage_bin(install_dir, stage, binaries)
        stage_lib(install_dir, stage, jar_paths)
        stage_etc(stage)
        stage_java_configs(stage)
        stage_db(stage)
        stage_environments(stage)
        stage_schemas(install_dir, stage)
        stage_scripts(stage)
        print()

        print("=== creating tarball ===")
        tarball_path = create_tarball(stage, args.output_dir.resolve(), artefact_name)
        size_mib = tarball_path.stat().st_size / (1024 * 1024)
        print(f"  {tarball_path}  ({size_mib:.1f} MiB)")
        print()

    print("=== done ===")


if __name__ == "__main__":
    main()
