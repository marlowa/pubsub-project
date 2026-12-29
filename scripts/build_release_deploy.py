#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Convenience wrapper: build (no tests) -> release -> deploy.

Aborts on the first failure; each stage is announced so it is clear
where a failure occurred.
"""

from __future__ import annotations
import shutil
import argparse
import subprocess
import sys
from pathlib import Path
import build


def step(label: str) -> None:
    """Prints a heading naming the step about to run."""
    print(f"\n=== {label} ===")


def run(cmd: list[str], description: str) -> None:
    """Runs @p cmd as the step @p description, and stops this script with the command's own exit status if it fails."""
    step(description)
    print(f"Running: {' '.join(cmd)}")
    result = subprocess.run(cmd, check=False)
    if result.returncode != 0:
        print(f"\nERROR: {description} failed with exit code {result.returncode}",
              file=sys.stderr)
        sys.exit(result.returncode)


def staging_directory_name(args: argparse.Namespace) -> str:
    """The directory build.py stages this build into, named by its platform and its flavour, such as installed-debug. The
    same directory is cleaned, packed and deployed to, so a Debug or instrumented build never replaces the release programs
    in installed/, and a build in the Rocky container, which shares the project's directory, never replaces the host's."""
    return build.install_directory_name(argparse.Namespace(coverage=False, asan=args.asan, tsan=args.tsan, valgrind=args.valgrind,
                                                           debug=args.debug, clang_tidy=False, compiler=None))


def main() -> int:
    """Builds without tests, makes a release and deploys it, each as a step that stops everything if it fails; returns 0
    when all three succeeded."""
    parser = argparse.ArgumentParser(
        description="Build (no tests), release, and deploy the pubsub project."
    )
    parser.add_argument("--skip-db",       action="store_true", help="Pass --skip-db to deploy.py")
    parser.add_argument("--drop-db",       action="store_true", help="Pass --drop-db to deploy.py (drop and recreate DB)")
    parser.add_argument("--db-port", type=int, metavar="PORT",
                        help="PostgreSQL port, overriding the [db] section of the environment file "
                             "(passed to deploy.py)")
    parser.add_argument("--sudo-postgres", action="store_true", help="Pass --sudo-postgres to deploy.py")
    parser.add_argument("--debug",         action="store_true", help="Pass --debug to build.py (Debug build type)")
    parser.add_argument("--asan",          action="store_true", help="Pass --asan to build.py")
    parser.add_argument("--tsan",          action="store_true", help="Pass --tsan to build.py")
    parser.add_argument("--valgrind",      action="store_true", help="Pass --valgrind to build.py")
    parser.add_argument("--no-pylint",     action="store_true", help="Pass --no-pylint to build.py")
    parser.add_argument("--no-cpp",        action="store_true", help="Pass --no-cpp to build.py")
    parser.add_argument("--no-doxygen",    action="store_true", help="Pass --no-doxygen to build.py")
    args = parser.parse_args()

    if args.asan and args.tsan:
        sys.exit("error: --asan and --tsan are mutually exclusive")
    if args.valgrind and (args.asan or args.tsan):
        sys.exit("error: --valgrind cannot be combined with --asan or --tsan")


    script_dir = Path(__file__).resolve().parent
    # The tree above scripts/. Sibling scripts are reached through script_dir;
    # everything the project owns -- release/, installed/ -- hangs off project_root.
    project_root = script_dir.parent
    install_dir = project_root / staging_directory_name(args)
    release_dir = project_root / "release"

    # ── Clean ──────────────────────────────────────────────────────────────────
    if args.no_cpp:
        print(f"NOTE: --no-cpp set; skipping clean of {install_dir}")
    else:
        print(f"cleaning out {install_dir}")
        shutil.rmtree(install_dir, ignore_errors=True)

    # ── Build ──────────────────────────────────────────────────────────────────
    build_args = [sys.executable, str(script_dir / "build.py"), "--no-tests"]
    if args.debug:
        build_args.append("--debug")
    if args.asan:
        build_args.append("--asan")
    if args.tsan:
        build_args.append("--tsan")
    if args.valgrind:
        build_args.append("--valgrind")
    if args.no_pylint:
        build_args.append("--no-pylint")
    if args.no_cpp:
        build_args.append("--no-cpp")
    if args.no_doxygen:
        build_args.append("--no-doxygen")
    run(build_args, "BUILD")

    # ── Release ────────────────────────────────────────────────────────────────
    mode = "debug" if args.debug else "release"
    sanitizer = "asan" if args.asan else ("tsan" if args.tsan else ("valgrind" if args.valgrind else "none"))
    release_args = [sys.executable, str(script_dir / "release.py"), "--mode", mode, "--install-dir", str(install_dir)]
    if sanitizer != "none":
        release_args += ["--sanitizer", sanitizer]
    run(release_args, "RELEASE")

    # Filtered by platform, not just newest: release/ is shared with the Rocky container
    # through a bind mount, so a gcc-8.5 artefact lands beside the host's and is often
    # the newer of the two.
    tarballs = sorted((p for p in release_dir.glob("pubsub-*.tar.gz")
                       if build.artefact_belongs_to_this_platform(p.name)),
                      key=lambda p: p.stat().st_mtime, reverse=True)
    if not tarballs:
        print(f"ERROR: no release tarball for this platform found in {release_dir}", file=sys.stderr)
        return 1
    tarball = tarballs[0]
    print(f"  tarball: {tarball}")

    # ── Deploy ─────────────────────────────────────────────────────────────────
    deploy_args = [sys.executable, str(script_dir / "deploy.py"), "--artefact", str(tarball),
                   "--install-dir", str(install_dir)]
    if args.skip_db:
        deploy_args.append("--skip-db")
    if args.drop_db:
        deploy_args.append("--drop-db")
    if args.db_port is not None:
        deploy_args.extend(["--db-port", str(args.db_port)])
    if args.sudo_postgres:
        deploy_args.append("--sudo-postgres")
    run(deploy_args, "DEPLOY")

    step("DONE")
    return 0


if __name__ == "__main__":
    sys.exit(main())
