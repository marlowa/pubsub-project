#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
devsetup.py — build, package, stop, deploy and check in one step for the developer sandbox.

Equivalent to running:
  python3 build.py  [build options]
  python3 release.py
  python3 devenv.py --env environments/dev.toml stop
  python3 deploy.py --artefact release/pubsub-<ver>-<hash>.tar.gz \\
                    --env environments/dev.toml \\
                    --install-dir <the directory build.py staged into>  [deploy options]
  python3 auth_service_test.py --tls --scenario all <the install directory>
  python3 fix_capture_test.py <the install directory>

The last two start the authentication service, and the FIX gateway with it, on their own from the deployed install,
with configurations they write, and check what each does. They are the only checks that start those components without
the rest of the venue, so a component that can no longer start from the configuration they write fails here, rather
than going unnoticed until someone runs them by hand. They are left out with --no-tests.

The stop step prevents "Text file busy" errors when overwriting binaries that
are still running from a previous sandbox session.

Use the individual scripts directly when you need finer control (e.g. deploying
an existing artefact, deploying to a different environment, or releasing without
immediately deploying).

Usage:
  ./devsetup.py [options]
"""

from __future__ import annotations
import argparse
import subprocess
import sys
from pathlib import Path

import environment_file
import target_platform
import build

_SCRIPT_DIR = Path(__file__).resolve().parent
# The tree above scripts/. Sibling scripts are reached through the script directory;
# everything the project owns -- environments/, db/, installed/ -- hangs off here.
_PROJECT_ROOT = _SCRIPT_DIR.parent


def _staging_dir() -> Path:
    """The directory build.py stages into on this platform, which deploy must also use.

    All four steps have to name the same directory. On Rocky or Red Hat 8 it is installed-rocky8/ or installed-rhel8/,
    so that a gcc 8.5 tree cannot overwrite the development host's gcc 13 one in a project tree the two share through
    the container's bind mount. Binaries written over the host's tree carry a run path of /opt/deps, which exists only
    inside the container, so every one of them would then fail to start with exit status 127.

    deploy.py would arrive at the same directory from the development environment file, whose install directory is the
    relative path "installed" (see target_platform.environment_path()). It is still named here on the command line,
    because devsetup.py may be given another environment file, and one whose install directory is absolute, such as
    /opt/pubsub, must not send a developer's build there.
    """
    return target_platform.environment_path(_PROJECT_ROOT, "installed")


def _run(command: list[str], step: str, cwd: Path | None = None) -> None:
    """Runs @p command, in @p cwd when it is given, under a banner naming @p step; stops devsetup, saying which step
    failed and what was run, if the command fails."""
    print(f"\n{'='*60}")
    print(step)
    print('='*60)
    sys.stdout.flush()
    result = subprocess.run(command, cwd=cwd, check=False)
    if result.returncode != 0:
        # Which step died, and what was run. The bare exit that stood here left a
        # failed deploy looking like a failed build: the banner above is the last thing printed
        # before the shell prompt returns, and it names the step that was starting, not ending.
        print(f"\nerror: {step} failed with exit code {result.returncode}", file=sys.stderr)
        print(f"  $ {' '.join(str(part) for part in command)}", file=sys.stderr)
        sys.exit(result.returncode)


def _find_tarball() -> Path:
    """The newest release tarball built for this platform.

    Filtered by platform, not just newest: release/ is shared with the Rocky container
    through a bind mount, so a gcc-8.5 artefact lands beside the host's and is often the
    newer of the two. Deploying it puts binaries on the host that die at startup.
    """
    release_dir = _PROJECT_ROOT / "release"
    tarballs = sorted(
        (p for p in release_dir.glob("pubsub-*.tar.gz")
         if build.artefact_belongs_to_this_platform(p.name)),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    if not tarballs:
        sys.exit(f"error: no tarball for this platform found in {release_dir} "
                 f"after release step")
    return tarballs[0]


def _prune_old_artefacts(keep: int) -> None:
    """Delete this platform's older release tarballs, keeping the newest `keep` of them.

    The sandbox loop makes one artefact per cycle and each is around 94 MB, so a day of
    rapid iteration leaves a gigabyte of tarballs nobody will deploy again. Pruning before
    the release step means the disk holds what the loop needs and no more.

    Only this platform's artefacts, for the reason _find_tarball gives: release/ is shared
    with the Rocky container through a bind mount, and a host cycle must not delete the
    gcc-8.5 tree's artefact just because it is older.

    Only in devsetup.py, which is the developer sandbox. release.py is also how a real
    release is cut, and deleting previous artefacts there would throw away the thing
    somebody may need to roll back to.
    """
    if keep < 0:
        return
    release_dir = _PROJECT_ROOT / "release"
    if not release_dir.is_dir():
        return
    mine = sorted(
        (p for p in release_dir.glob("pubsub-*.tar.gz")
         if build.artefact_belongs_to_this_platform(p.name)),
        key=lambda p: p.stat().st_mtime,
        reverse=True,
    )
    # The release about to be made is not among these, so `keep` counts what survives
    # alongside it: keep=1 leaves one to roll back to.
    doomed = mine[keep:]
    if not doomed:
        return
    freed = sum(p.stat().st_size for p in doomed)
    for path in doomed:
        path.unlink()
    print(f"  pruned {len(doomed)} old artefact(s), {freed / 1_000_000:.0f} MB "
          f"({len(mine) - len(doomed)} kept)")


def _deploy_command(args: argparse.Namespace, tarball: Path) -> list[str]:
    """The command that deploys the release @p tarball to the install directory, with the deploy options in @p args."""
    command = [
        sys.executable, str(_SCRIPT_DIR / "deploy.py"),
        "--artefact", str(tarball),
        "--env", str(args.env),
        "--install-dir", str(_staging_dir()),
    ]
    for option in ("skip_db", "skip_create_db", "skip_certs", "force_certs", "drop_db", "sudo_postgres"):
        if getattr(args, option):
            command.append("--" + option.replace("_", "-"))
    if args.db_port is not None:
        command.extend(["--db-port", str(args.db_port)])
    return command


def _run_standalone_component_tests() -> None:
    """Runs auth_service_test.py, every scenario over TLS, and fix_capture_test.py against the install just deployed,
    from the project root, since each writes its temporary files under tmp/ in the directory it is run from; stops
    devsetup if either fails."""
    install_dir = str(_staging_dir())
    _run([sys.executable, str(_SCRIPT_DIR / "auth_service_test.py"), "--tls", "--scenario", "all", install_dir],
         "Step 5/5: the authentication service on its own (auth_service_test.py)", cwd=_PROJECT_ROOT)
    _run([sys.executable, str(_SCRIPT_DIR / "fix_capture_test.py"), install_dir],
         "Step 5/5: the FIX gateway's capture, on its own (fix_capture_test.py)", cwd=_PROJECT_ROOT)


def main() -> None:
    """Reads the arguments, then runs the developer loop in turn: the build, the release, the deployment and the tests,
    each as its own step, stopping at the first that fails."""
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )

    # Build options (forwarded to build.py)
    build_group = parser.add_argument_group("build options")
    build_group.add_argument("--clean", action="store_true",
        help="clean before building")
    build_group.add_argument("--build-dir", metavar="DIR",
        help="build directory, forwarded to build.py. Needed when building for a "
             "different target platform in a container: the repo is bind-mounted, so "
             "without this a gcc-8.5 build writes over the host's build tree.")
    build_group.add_argument("--no-tests", action="store_true",
        help="skip all tests")
    build_group.add_argument("--no-cpp-tests", action="store_true",
        help="skip C++ tests only")
    build_group.add_argument("--no-java-tests", action="store_true",
        help="skip Java tests only")
    build_group.add_argument("--no-java", action="store_true",
        help="skip Java admin service build")
    build_group.add_argument("--no-cpp", action="store_true",
        help="skip C++ build")
    build_group.add_argument("--no-doxygen", action="store_true",
        help="skip Doxygen documentation generation")
    build_group.add_argument("--skip-tla", action="store_true",
        help="skip the install-time TLA+ counterexample check and page generation")
    build_group.add_argument("--no-pylint", action="store_true",
        help="skip pylint, which checks all the Python under scripts/, db/ and python/, the tests included")
    build_group.add_argument("--no-pytest", action="store_true",
        help="skip both Python test suites, the DSL tests and the script tests (pytest)")
    build_group.add_argument("--jobs", "-j", type=int, metavar="N",
        help="parallel C++ build jobs")

    # Deploy options (forwarded to deploy.py)
    deploy_group = parser.add_argument_group("deploy options")
    deploy_group.add_argument(
        "--env", type=Path,
        default=_PROJECT_ROOT / "environments" / "dev.toml",
        metavar="PATH",
        help="environment TOML for deploy (default: environments/dev.toml)",
    )
    deploy_group.add_argument("--skip-db", action="store_true",
        help="skip database creation and credential export")
    deploy_group.add_argument("--skip-create-db", action="store_true",
        help="skip database creation but still export credentials")
    deploy_group.add_argument("--skip-certs", action="store_true",
        help="skip TLS certificate generation")
    deploy_group.add_argument("--force-certs", action="store_true",
        help="regenerate TLS certificates even if they already exist")
    deploy_group.add_argument("--drop-db", action="store_true",
        help="drop and recreate the database before applying changesets (destructive)")
    deploy_group.add_argument("--db-port", type=int, metavar="PORT",
        help="PostgreSQL port, overriding the [db] section of the environment file "
             "(forwarded to deploy.py, which also rewrites the admin service's JDBC URL)")
    deploy_group.add_argument("--sudo-postgres", action="store_true",
        help="prefix psql commands with 'sudo -u postgres'")

    parser.add_argument("--keep-releases", type=int, default=1, metavar="N",
        help="how many of this platform's previous release tarballs to keep, deleted before the "
             "release step (default: 1; use -1 to keep every one). Each is around 94 MB and the "
             "sandbox loop makes one per cycle")

    args = parser.parse_args()

    # Step 1: build
    build_cmd = [sys.executable, str(_SCRIPT_DIR / "build.py")]
    if args.clean:
        build_cmd.append("--clean")
    if args.no_tests:
        build_cmd.append("--no-tests")
    if args.no_cpp_tests:
        build_cmd.append("--no-cpp-tests")
    if args.no_java_tests:
        build_cmd.append("--no-java-tests")
    if args.no_java:
        build_cmd.append("--no-java")
    if args.no_cpp:
        build_cmd.append("--no-cpp")
    if args.no_doxygen:
        build_cmd.append("--no-doxygen")
    if args.skip_tla:
        build_cmd.append("--skip-tla")
    if args.no_pylint:
        build_cmd.append("--no-pylint")
    if args.no_pytest:
        build_cmd.append("--no-pytest")
    if args.jobs:
        build_cmd += ["-j", str(args.jobs)]
    if args.build_dir:
        build_cmd += ["--build-dir", args.build_dir]
    _run(build_cmd, "Step 1/5: build")

    # Step 2: release, after clearing out artefacts the loop has finished with.
    _prune_old_artefacts(args.keep_releases)
    _run([sys.executable, str(_SCRIPT_DIR / "release.py")], "Step 2/5: release")

    tarball = _find_tarball()
    print(f"\n  artefact: {tarball}")

    # Step 3: stop any running sandbox (prevents ETXTBSY when overwriting binaries)
    _run(
        [sys.executable, str(_SCRIPT_DIR / "devenv.py"),
         "--env", str(args.env), "stop"],
        "Step 3/5: stop running sandbox",
    )

    _run(_deploy_command(args, tarball), "Step 4/5: deploy")

    # Step 5: the components that start on their own
    if args.no_tests:
        print("\nNOTE: --no-tests is set; skipping step 5, the checks of the components that start on their own")
    else:
        _run_standalone_component_tests()

    _print_how_to_start_the_venue(args.env)


def _print_how_to_start_the_venue(env_file: Path) -> None:
    """Print, at the end of a successful run, how to start the venue and how to reach the FIX test client."""
    print()
    print("="*60)
    print("devsetup complete.")
    print("Start the sandbox with:  python3 devenv.py start")
    print()
    print("That carries on from whatever the write-ahead logs and the open-order regions already hold, which may be")
    print("left by an earlier run such as ha_test. If that run used the same trading day, the venue comes up already")
    print("open, and the start-of-day requests are answered AlreadyPast and AlreadyInPhase.")
    print()
    print("To start a new trading day from nothing, delete them first:")
    print("  python3 devenv.py start --fresh-wal --fresh-book")
    _print_fix_test_client_details(env_file)
    print("="*60)


def _print_fix_test_client_details(env_file: Path) -> None:
    """Print the address of the FIX test client's web page, and the comp ids and passwords it can log on with.

    Both are read from the environment file that was deployed, so the reminder stays right when that file changes.
    The passwords are the development ones that the environment file holds in plain text.
    """
    environment = environment_file.read_environment(env_file).settings
    server_port = environment.get("fix_test_client", {}).get("server_port")
    if server_port is None:
        return
    print()
    print(f"Once the venue is open, the FIX test client's web page is at:  http://localhost:{server_port}/")
    for credential in environment.get("fix_credentials", []):
        print(f"  log on with comp id {credential['comp_id']}, password {credential['password']}")
    if environment.get("oar", {}).get("enabled", False) and "order_viewer" in environment:
        print(f"The orders published to Kafka are shown at:  http://localhost:{environment['order_viewer']['listen_port']}/")


if __name__ == "__main__":
    main()
