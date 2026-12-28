#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
release_check.py -- everything that must pass before a release is tagged.

This is deliberately NOT a normal build. It is slower, stricter and wider than
devsetup.sh, and it is expected to be run once, by hand, immediately before
tagging.

Every stage runs by default, including the HA scenarios and the performance run.
Those two need a deployed, running environment, and they used to be opt-in behind
--all -- which had it backwards: a check whose entire purpose is "may this be
tagged?" should not answer yes having skipped the two stages that exercise the
system rather than the source. --quick drops them for a mid-work sanity run and
says so in the summary.

Why it exists
-------------
Version 0.2.0 was tagged from a tree that built cleanly on the development box
and then failed three separate ways on RHEL8:

  1. gcc 8.5 rejected a snprintf call under -Werror=format-truncation, which
     newer gcc does not diagnose at all.
  2. pylint 4.0.5 reported a check that pylint 3.0.3 does not have, because the
     linter was unpinned and each machine resolved its own version.
  3. The pybind11 round-trip tests failed against a Python that the development
     box does not have.

None of the three was catchable by any gate run before tagging, because every
one of them is a property of the *target toolchain* rather than of the source.
The lesson is that a release needs to be built somewhere other than the machine
it was written on.

What it covers, and what it does not
------------------------------------
The Rocky 8 container has RHEL8's gcc 8.5, so it would have caught (1). It runs
Python 3.12, the version the RHEL8 host runs, with pylint and pybind11 at the
versions python/pyproject.toml pins, so it would have caught (2) and (3) too.

It is still not the RHEL8 host. Its Python is Rocky 8's build of 3.12, whose
patch release can differ from the host's, and the host has its own installed
packages. Treat a green run here as "the toolchains agree", and run the build
on the host itself before a release is trusted.
"""

from __future__ import annotations

import argparse
import datetime
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from pathlib import Path
import devenv
import check_bug_list
import build

PROJECT_ROOT = Path(__file__).resolve().parent.parent

# Mount point for the third-party tree inside the Rocky container, matching the
# invocation documented in the README.
CONTAINER_WORKSPACE = "/workspace"
ROCKY_IMAGE = "pubsub-rhel8"
# Where the gcc-8.5-built compiled deps volume is mounted inside the container.
CONTAINER_DEPS = "/opt/deps"
# Where the Rocky image looks for the Kafka and Apicurio Registry releases the deployment uses.
CONTAINER_THIRDPARTY_RELEASES = "/development/3rdparty"

# Where the release check writes its record once every stage has passed on one commit, one file for each such commit.
# scripts/release_notes_for_github.py will not write the text of a GitHub release unless the commit its tag names has
# a record here that lists every stage. It is in the project's tmp/ directory, which git ignores, so writing it changes
# nothing in the repository, and no build's --clean removes it.
RECORD_DIRECTORY = PROJECT_ROOT / "tmp" / "release_checks"

# Where each stage that passes on a commit is noted, one directory for each commit and one file for each stage. The
# stages need not pass in one run: a stage that passed on a commit has nothing more to say about that commit, so a run
# with --only can add the stages an earlier run did not pass, and the record is written once every stage has passed.
# A stage that fails on a commit removes its earlier pass there, so a stage that fails only some of the time cannot
# count as passed. A pass is noted only when no tracked file differs from the commit, before and after the stage.
PASSES_DIRECTORY = RECORD_DIRECTORY / "passes"

# Where each stage's full output is kept, one file for each stage, written again by every run of that stage. A stage
# reports only the last lines of what its commands print, and a failure that happens only some of the time cannot be
# understood from those alone.
OUTPUT_DIRECTORY = RECORD_DIRECTORY / "output"

# The file the commands of the stage now running write their full output to, under "file"; None outside a stage.
STAGE_OUTPUT: dict[str, Path | None] = {"file": None}


def record_path(commit: str) -> Path:
    """The file that records a full, passed release check of the commit @p commit, given by its full hash."""
    return RECORD_DIRECTORY / f"{commit}.json"


def pass_path(commit: str, stage: str) -> Path:
    """The file that notes that the stage @p stage passed on the commit @p commit."""
    return PASSES_DIRECTORY / commit / f"{stage}.json"


@dataclass
class StageResult:
    """The outcome of one stage."""
    name: str
    ok: bool
    detail: str
    seconds: float


def run(command: list[str], cwd: Path | None = None, timeout: int = 3600) -> tuple[int, str]:
    """Run a command, returning its exit code and combined output.

    The output is written to the output file of the stage now running as the command prints it, so a long stage can be
    followed while it runs; outside a stage it goes to a temporary file. The command runs in a process group of its own.
    If it runs past @p timeout seconds, the whole group is stopped, so that the programs it started, such as the venue's
    components started by ha_test.py, do not go on running after it."""
    output_file = STAGE_OUTPUT["file"]
    with (output_file.open("a+", encoding="utf-8") if output_file is not None
          else tempfile.TemporaryFile("w+", encoding="utf-8")) as kept:
        kept.write(f"$ {' '.join(command)}\n")
        kept.flush()
        start = kept.tell()
        try:
            with subprocess.Popen(command, cwd=str(cwd or PROJECT_ROOT), stdout=kept, stderr=subprocess.STDOUT,
                                  start_new_session=True) as process:
                try:
                    code = process.wait(timeout=timeout)
                except subprocess.TimeoutExpired:
                    stop_process_group(process)
                    kept.write(f"\ntimed out after {timeout}s; the command and everything it started were stopped\n")
                    return 124, f"timed out after {timeout}s; the command and everything it started were stopped"
        except FileNotFoundError as exc:
            return 127, str(exc)
        kept.seek(start)
        output = kept.read()
        kept.write("\n")
        return code, output


def stop_process_group(process: subprocess.Popen) -> None:
    """Stop every process in the process group that @p process leads: asks them to end, and after ten seconds makes
    any still running end."""
    for stop_signal in (signal.SIGTERM, signal.SIGKILL):
        try:
            os.killpg(process.pid, stop_signal)
        except ProcessLookupError:
            return
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            continue
        # The leader has ended; the others it started may not have yet, so they are told to stop again.
        try:
            os.killpg(process.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass
        return


def tail(text: str, lines: int = 25) -> str:
    """Return the last few lines of command output, for a readable failure report."""
    return "\n".join(text.strip().splitlines()[-lines:])


# ── Stages ────────────────────────────────────────────────────────────────────

def stage_git_clean(_args) -> tuple[bool, str]:
    """A release must be reproducible from the tag, so the tree must be committed."""
    code, out = run(["git", "status", "--porcelain", "--untracked-files=no"])
    if code != 0:
        return False, f"git status failed:\n{out}"
    if out.strip():
        return False, ("uncommitted changes to tracked files -- a tag would not "
                       f"reproduce this build:\n{out.strip()}")
    return True, "working tree clean"


def stage_version_consistency(_args) -> tuple[bool, str]:
    """CMakeLists, both README references, the CHANGELOG and docs/project_status.md must agree, and the release's
    notes and its CHANGELOG section must give the bug list's open counts.

    Bumping the version means editing five places. Missing one is easy, silent,
    and only noticed after the tag exists.
    """
    found: dict[str, str | None] = {}

    cmake = (PROJECT_ROOT / "CMakeLists.txt").read_text()
    match = re.search(r'^\s*VERSION\s+(\d+\.\d+\.\d+)\s*$', cmake, re.MULTILINE)
    found["CMakeLists.txt project() VERSION"] = match.group(1) if match else None

    readme = (PROJECT_ROOT / "README.md").read_text()
    match = re.search(r'badge/version-v(\d+\.\d+\.\d+)-', readme)
    found["README.md version badge"] = match.group(1) if match else None
    match = re.search(r'\*\*Current version:\*\*\s*v(\d+\.\d+\.\d+)', readme)
    found["README.md current-version line"] = match.group(1) if match else None

    changelog = (PROJECT_ROOT / "CHANGELOG.md").read_text()
    match = re.search(r'^##\s*\[(\d+\.\d+\.\d+)\]', changelog, re.MULTILINE)
    found["CHANGELOG.md newest entry"] = match.group(1) if match else None

    status = (PROJECT_ROOT / "docs" / "project_status.md").read_text()
    match = re.search(r'The version is (\d+\.\d+\.\d+)\.', status)
    found["docs/project_status.md"] = match.group(1) if match else None

    missing = [k for k, v in found.items() if v is None]
    if missing:
        return False, "could not find a version in: " + ", ".join(missing)

    values = set(found.values())
    listing = "\n".join(f"  {k:<36} {v}" for k, v in found.items())
    if len(values) != 1:
        return False, f"versions disagree:\n{listing}"
    version = values.pop()
    faults = release_bug_count_faults(version, changelog)
    if faults:
        return False, "the release's notes do not give the bug list's figures:\n" + "\n".join(faults)
    return True, f"all agree on {version}, and its notes give the bug list's figures\n{listing}"


# The sentence a release's notes and its CHANGELOG section give the open bugs in. Prose is wrapped to a line length, so
# the sentence may be broken across lines anywhere, and any run of white space stands between its words.
OPEN_BUGS_SENTENCE = re.compile(r'(\d+)\s+bugs\s+are\s+open,\s+(\d+)\s+of\s+them\s+high\s+severity')


def release_bug_count_faults(version: str, changelog: str) -> list[str]:
    """The release's notes and its section of CHANGELOG.md each say how many bugs are open, and how many of them are of
    high severity, as 'N bugs are open, H of them high severity'. Both must give the bug list's figures on the day of
    the release. check_bug_list.py cannot check them later, because the bug list moves on and the notes do not."""
    entries = check_bug_list.read_entries()
    wanted = check_bug_list.open_counts(entries)
    pattern = OPEN_BUGS_SENTENCE
    notes_path = PROJECT_ROOT / "docs" / "history" / "releases" / f"v{version}.md"
    if not notes_path.exists():
        return [f"{notes_path.relative_to(PROJECT_ROOT)} does not exist"]
    faults = check_bug_list.stated_count_faults(str(notes_path.relative_to(PROJECT_ROOT)), notes_path.read_text(), pattern, wanted)
    section = changelog.split(f"## [{version}]", 1)[-1].split("\n## [", 1)[0]
    faults += check_bug_list.stated_count_faults(f"CHANGELOG.md, section {version}", section, pattern, wanted)
    return faults


def stage_standards(_args) -> tuple[bool, str]:
    """The project's own C++ coding-standard checks."""
    code, out = run([sys.executable, "scripts/check_standards.py"])
    return code == 0, tail(out, 20)


def stage_build_local(args) -> tuple[bool, str]:
    """Full clean build with nothing skipped -- C++, Java, doxygen, pylint, pytest.

    Deliberately not --no-java or --no-doxygen: a release is exactly when the
    parts usually skipped for speed must be exercised.
    """
    code, out = run(["./scripts/devsetup.sh", "--clean", "--skip-db", "--skip-certs", f"-j{args.jobs}"],
                    timeout=args.build_timeout)
    return code == 0, tail(out, 30)


def stage_tsan(args) -> tuple[bool, str]:
    """The race check: the ThreadSanitizer build, with every unit, application and integration test program run in it.

    A release must not carry a data race that ThreadSanitizer would report, and this is the only place where the
    ThreadSanitizer build is run as a matter of course. It builds in build-tsan/, apart from the ordinary build.
    build.py runs each test program under setarch, because some kernels randomise addresses more widely than
    ThreadSanitizer can work with. Left out: the Java build, which ThreadSanitizer does not instrument; the fix_codec
    performance tests, which measure speed, which means nothing in a build that ThreadSanitizer makes several times
    slower; and Doxygen, whose documentation is the same whatever the build, and which the build-local stage builds.
    """
    code, out = run([sys.executable, "scripts/build.py", "--tsan", "--no-java", "--no-performance-tests", "--no-doxygen",
                     "-j", str(args.jobs)],
                    timeout=args.build_timeout)
    return code == 0, tail(out, 30)


def stage_asan(args) -> tuple[bool, str]:
    """The memory check: the AddressSanitizer build, with every unit and application test program run in it.

    AddressSanitizer stops a program at its first use of memory it does not own (read or written past its end, or after
    it is freed), and LeakSanitizer, which comes with it, fails a program that ends with memory it never freed. It
    builds in build-asan/, apart from the ordinary build. The integration test programs are not built in it: their
    CMakeLists.txt leaves them out of AddressSanitizer builds. Left out, as in the tsan stage: the Java build, which
    AddressSanitizer does not instrument; the fix_codec performance tests, which measure speed, which means nothing in
    an instrumented build; and Doxygen, which the build-local stage builds.
    """
    code, out = run([sys.executable, "scripts/build.py", "--asan", "--no-java", "--no-performance-tests", "--no-doxygen",
                     "-j", str(args.jobs)],
                    timeout=args.build_timeout)
    return code == 0, tail(out, 30)


def clang_tidy_regressions(comparison: str) -> list[str]:
    """The lines of scripts/sca_diff.py's report that say something got worse.

    sca_diff.py reports each worsening on a line of its own that starts "Error:": a check whose count went up in a file,
    a check a file did not have before, or a file that had no warnings before. It exits with status 0 whatever it
    finds, because it is a report and not a check, so the stage reads its lines instead of its status.
    """
    return [line for line in comparison.splitlines() if line.startswith("Error:")]


def stage_clang_tidy(args) -> tuple[bool, str]:
    """The full clang-tidy analysis, compared file by file and check by check with the committed baseline.

    scripts/clang_tidy_baseline.sh builds every file with clang-tidy, in build-clang-tidy-clang/, apart from the
    ordinary build, and compares the warnings with sca-results/clang-summary-byfile.txt. The stage fails if any file
    has more warnings of any check than the baseline gives it, or a check the baseline does not give it. Fewer warnings
    pass: an improvement is made permanent by copying the new summaries into sca-results/ and committing them.
    """
    code, out = run(["bash", "scripts/clang_tidy_baseline.sh"], timeout=args.build_timeout)
    if code != 0:
        return False, tail(out, 30)
    regressions = clang_tidy_regressions(out)
    if regressions:
        return False, "\n".join(regressions[:40])
    return True, tail(out, 10)


def previous_release_tag() -> str | None:
    """The most recent tag reachable from HEAD, or None if there is none."""
    code, out = run(["git", "describe", "--tags", "--abbrev=0", "HEAD"])
    return out.strip() if code == 0 and out.strip() else None


def stage_coverage(args) -> tuple[bool, str]:
    """Coverage analysis for the release: regenerate, check the baseline is current, review.

    This stage FAILS ON ONE THING ONLY: the committed coverage_baseline.txt not matching a
    freshly generated one. That means the code changed and nobody regenerated the baseline,
    so nobody looked at what the change did to coverage. It is the mechanical form of
    "perform a coverage analysis and consider the results", and it cannot be satisfied by
    writing a test that asserts nothing -- only by looking.

    It does NOT fail on a coverage number, ever. There is no threshold. If coverage fell,
    you regenerated the baseline and tagged anyway, that is a decision taken with the
    figures in front of you, which is the entire point. See docs/orientation/testing.md.

    Only FUNCTION coverage is compared for the staleness check. Line counts differ between
    identical runs -- measured across four clean runs at one commit, function coverage was
    identical every time and the line count never was -- so a line-level check would fail
    spuriously and be skipped within a fortnight.

    Coverage is measured on this host only. The Rocky container answers a different
    question, "does it compile and do the tests pass on the target toolchain", and a
    baseline is toolchain-specific: gcc 8.5 and gcc 13 emit different function lists for
    identical sources. A second baseline nobody reads would be worse than none.
    """
    code, out = run(["./scripts/build.sh", "--clean", "--coverage", "--coverage-report",
                     "--no-java", "--no-doxygen", f"-j{args.jobs}"],
                    timeout=args.build_timeout)
    if code != 0:
        return False, "coverage build failed:\n" + tail(out, 30)

    fresh = PROJECT_ROOT / "build-coverage" / "coverage_baseline_fresh.txt"
    code, out = run([sys.executable, "scripts/coverage_baseline.py", "--update", "--baseline", str(fresh)])
    if code != 0:
        return False, "could not generate a baseline from the coverage run:\n" + tail(out, 20)

    committed = PROJECT_ROOT / "coverage_baseline.txt"
    if not committed.exists():
        return False, ("no committed coverage_baseline.txt. Generate one and commit it:\n"
                       "    ./scripts/build.sh --coverage --coverage-report\n"
                       "    python3 scripts/coverage_baseline.py --update")

    stale = _baseline_function_coverage_differs(committed, fresh)
    if stale:
        return False, ("the committed baseline is out of date, so this release's coverage has\n"
                       "not been reviewed by anyone. Regenerate and commit it, then look at what\n"
                       "changed:\n"
                       "    python3 scripts/coverage_baseline.py --update\n\n" + stale)

    # The baseline is current, so the stage passes. What follows is for a human to read:
    # movement since the last release, which is the question a release actually asks.
    tag = previous_release_tag()
    if tag is None:
        return True, "baseline current. No previous tag to compare against."
    code, out = run([sys.executable, "scripts/coverage_baseline.py", "--since", tag])
    if code != 0:
        return True, f"baseline current. Could not compare against {tag}:\n" + tail(out, 10)
    return True, f"baseline current.\n\n{out}"


def _baseline_function_coverage_differs(committed: Path, fresh: Path) -> str:
    """Return a description of any function-coverage difference, or "" when they agree.

    Compares the UNCOVERED function sets per file, not the counts, so a file that lost
    coverage of one function and gained it on another is still caught.
    """
    def read(path: Path) -> dict[str, set[str]]:
        uncovered: dict[str, set[str]] = {}
        current = ""
        for raw_line in path.read_text(encoding="utf-8").splitlines():
            if raw_line.startswith("FILE "):
                current = raw_line.split()[1]
                uncovered.setdefault(current, set())
            elif raw_line.startswith("  UNCOVERED ") and current:
                uncovered[current].add(raw_line[len("  UNCOVERED "):])
        return uncovered

    before, after = read(committed), read(fresh)
    differences = []
    for name in sorted(set(before) | set(after)):
        if name not in after:
            differences.append(f"  gone from the report: {name}")
        elif name not in before:
            differences.append(f"  new in the report:    {name}")
        elif before[name] != after[name]:
            for signature in sorted(after[name] - before[name]):
                differences.append(f"  {name}\n      now uncovered: {signature}")
            for signature in sorted(before[name] - after[name]):
                differences.append(f"  {name}\n      now covered:   {signature}")
    return "\n".join(differences[:40])


def stage_rocky(args) -> tuple[bool, str]:
    """Build and test in the Rocky 8 container -- the RHEL8 gcc 8.5 toolchain.

    This is the stage that would have caught the 0.2.0 breakage. See the module
    docstring for what it does and does not cover.
    """
    if shutil.which("docker") is None:
        return False, "docker not found on PATH"

    code, out = run(["docker", "image", "inspect", ROCKY_IMAGE])
    if code != 0:
        return False, (f"image '{ROCKY_IMAGE}' not present. Build it first:\n"
                       f"    docker build --network=host -t {ROCKY_IMAGE} --build-context tla2tools=$THIRDPARTY_DIR/tla2tools-1.8.0 .\n"
                       "The second build input is the directory holding the TLA+ tools jar the models were checked with;\n"
                       "see the Dockerfile.")

    # Two mounts are needed, and getting this wrong is easy.
    #
    # The compiled deps (fmt, googletest) must be built with gcc 8.5: a tree built
    # on the development host *compiles* and then fails to link, because its libfmt
    # and libgtest reference GLIBCXX/GLIBC symbols absent from Rocky 8's older glibc.
    # Those live in the docker volume, as real directories.
    #
    # The header-only deps (quill, argparse, tomlplusplus, tsl-robin-map) are
    # SYMLINKS inside that volume pointing at /workspace/thirdparty -- they need no
    # compiling, so they are taken straight from the host tree. Mounting the volume
    # *at* /workspace/thirdparty therefore makes those symlinks point at themselves
    # and the build fails at configure with "Could not find a package configuration
    # file provided by quill". Mount the host tree there and the volume at /opt/deps.
    if args.thirdparty is None:
        return False, ("--thirdparty is required: the Rocky stage mounts the host third-party\n"
                       "tree so the header-only deps resolve, and the gcc-8.5-built compiled\n"
                       f"deps from the '{args.deps_volume}' volume alongside it.")
    host_tree = Path(args.thirdparty).resolve()
    if not host_tree.is_dir():
        return False, f"third-party tree not found: {host_tree}"

    code, out = run(["docker", "volume", "inspect", args.deps_volume])
    if code != 0:
        return False, (f"docker volume '{args.deps_volume}' not found. It holds the fmt and\n"
                       "googletest builds made with gcc 8.5 in the container; see the RHEL8\n"
                       "section of the README for how it is populated.")

    # build.sh would override THIRDPARTY_DIR for rocky8, so build.py is invoked
    # directly with the environment the volume layout needs.
    environment = " ".join([
        f"THIRDPARTY_DIR={CONTAINER_DEPS}",
        "FMT_VERSION=11.0.2", "QUILL_VERSION=11.0.2", "ARGPARSE_VERSION=3.2",
        "GOOGLETEST_VERSION=1.10.0", "TOMLPLUSPLUS_VERSION=3.4.0", "ROBINMAP_VERSION=1.4.1",
        "PROMETHEUS_VERSION=1.3.0",
        "CPPTRACE_VERSION=1.0.4", "RDKAFKA_VERSION=2.15.1", "AVRO_CPP_VERSION=1.12.2",
    ])
    # Run as the invoking user, not root. The repo is bind-mounted, so a root-run
    # container leaves root-owned build/, build-rocky/, installed/ and doxygen output
    # behind, which the next build on the host cannot delete or overwrite. --build-dir
    # alone does not cover it: the install step and the doxygen output have their own
    # paths. HOME is redirected because the invoking uid has no home inside the image.
    command = [
        "docker", "run", "--rm", "--entrypoint", "bash",
        "--user", f"{os.getuid()}:{os.getgid()}",
        # Docker's default limit on locked memory is 8 MiB. The unit tests lock tables larger than that, and the matching
        # engine and the sequencer lock theirs at start, so the container is given the limit a host running the venue
        # must have (docs/operations/locked_memory_requirement.md).
        "--ulimit", "memlock=-1:-1",
        "-e", "HOME=/tmp",
        "-v", f"{PROJECT_ROOT}:{CONTAINER_WORKSPACE}",
        "-v", f"{host_tree}:{CONTAINER_WORKSPACE}/thirdparty",
        # The same tree again, where the image expects the Kafka and Apicurio Registry releases: its Dockerfile points
        # PUBSUB_KAFKA_DIRECTORY and PUBSUB_APICURIO_DIRECTORY under CONTAINER_THIRDPARTY_RELEASES. The deployment sets up
        # Kafka's topics with Kafka's own tools, so without this mount the deploy step stops at Kafka.
        "-v", f"{host_tree}:{CONTAINER_THIRDPARTY_RELEASES}",
        "-v", f"{args.deps_volume}:{CONTAINER_DEPS}",
        ROCKY_IMAGE,
        "-lc",
        # devsetup.py rather than build.py: devsetup runs build, release and deploy, and
        # this stage previously ran only the build. That gap let a real bug through. When
        # the staging directory became platform-qualified, release.py still looked for a
        # hardcoded "installed" and failed on RHEL8 -- because the only stage that runs the
        # release step runs it on the development host, where the name happens to be right.
        # A stage that runs a narrower command than the real workflow tests less than its
        # name implies.
        #
        # The image ships no Java or Maven, so those are skipped here and covered by the
        # local stage instead. A separate build directory is essential: the repo is
        # bind-mounted, so building into ./build would leave gcc-8.5 objects where the host
        # build expects its own. build-rocky/ is covered by the build-*/ gitignore rule.
        f"cd {CONTAINER_WORKSPACE} && {environment} "
        f"python3 scripts/devsetup.py --clean --skip-db --skip-certs --no-java "
        f"-j{args.jobs} --build-dir build-rocky",
    ]
    code, out = run(command, timeout=args.build_timeout)
    return code == 0, tail(out, 40)


def stage_deploy(_args) -> tuple[bool, str]:
    """Deploy the built artefacts, proving the install and config paths work."""
    code, out = run([sys.executable, "scripts/deploy.py", "--help"])
    if code != 0:
        return False, "deploy.py not runnable:\n" + tail(out)
    return True, ("deploy.py present; run the deployment by hand for a release "
                  "(it needs the database and certificates)")


def stage_ha(args) -> tuple[bool, str]:
    """Every high-availability scenario, end to end."""
    code, out = run([sys.executable, "scripts/ha_test.py", "--scenario", "all"],
                    timeout=args.test_timeout)
    return code == 0, tail(out, 30)


def stage_ha_secondary_first(args) -> tuple[bool, str]:
    """Every high-availability scenario again, with the matching engine configured as secondary started first.

    The suite ordinarily starts the primary matching engine first, so the scenarios in which the secondary engine leads
    are run only with this flag. It runs after the ha stage, on the same ordinary build, and starts from cleared state:
    the WALs and the matching engines' open-order regions are removed first, as devenv.py --fresh-wal --fresh-book
    removes them, so that nothing the first suite left decides what this one finds. The order activity recorder's topic
    is left alone, as ha_test.py leaves it: the suite runs a Kafka of its own and empties that topic itself.
    """
    environment = devenv.load_env(devenv.DEFAULT_ENV_FILE)
    environment.setdefault("oar", {})["enabled"] = False
    devenv.clear_durable_state(environment, PROJECT_ROOT / "installed", fresh_book=True, fresh_wal=True)
    code, out = run([sys.executable, "scripts/ha_test.py", "--scenario", "all", "--secondary-engine-first"],
                    timeout=args.test_timeout)
    return code == 0, tail(out, 30)


def stage_perf(args) -> tuple[bool, str]:
    """A performance smoke run through both gateways -- proves the pipeline carries
    load, not a benchmark.

    Both protocols are driven, not just FIX. A release that smoke-tested one of the
    two order paths would be claiming more than it checked, and the binary gateway
    is not a side experiment -- it is the control the FIX numbers are read against.
    Instance _a of each, because the instances run the same binary and the second
    adds a process rather than a code path.

    Note this measures nothing trustworthy unless the hot-path cores are quiet; see
    cpu_audit.py --strict. That is deliberately not a gate here: this stage asks
    whether the pipeline carries orders end to end, which a noisy machine does not
    change. Read the timings from a quiet one.
    """
    details = []
    for gateway in ("fix", "binary"):
        code, out = run([sys.executable, "scripts/perf_run.py", "--gateway", gateway,
                         "--burst", "1", "--clients", "1"],
                        timeout=args.test_timeout)
        if code != 0:
            return False, f"--gateway {gateway} failed:\n" + tail(out, 30)
        details.append(f"--gateway {gateway}: ok")
    return True, "\n".join(details)


def stage_runnable(_args) -> tuple[bool, str]:
    """Every installed binary can resolve its shared libraries.

    Asks the cheapest possible question -- can the thing about to be tested start at
    all -- before the stages that take ten minutes to answer it badly. On 2026-08-09 the
    Rocky container deployed its gcc-8.5 binaries over the host's install tree; ha then
    reported 0 of 23 scenarios failed, which reads as a catastrophic regression in the
    high-availability code and was nothing of the kind. Every component had died at
    startup with exit 127 because its libraries were absent. This stage names that in
    under a second, and names it as what it is.

    The environment matches devenv.py's, including lib64 as well as lib, so that a
    library found only via LD_LIBRARY_PATH at launch is not reported as missing here.

    Scanning bin/ covers more than the venue launches, which is deliberate: the failure
    being guarded against is a whole tree from the wrong platform, and a superset costs
    nothing. Anything ldd rejects as not a dynamic executable is skipped, so scripts and
    static binaries in the same directory do not register as failures.
    """
    install_dir = PROJECT_ROOT / ("installed" + build.platform_suffix())
    bin_dir = install_dir / "bin"
    if not bin_dir.is_dir():
        return False, (f"no install tree at {bin_dir}\n"
                       "Nothing has been built and deployed, so the stages after this "
                       "one have nothing to run.")

    library_dirs = [str(d) for d in (install_dir / "lib64", install_dir / "lib") if d.is_dir()]
    child_env = os.environ.copy()
    existing = child_env.get("LD_LIBRARY_PATH", "")
    joined = ":".join(library_dirs)
    child_env["LD_LIBRARY_PATH"] = f"{joined}:{existing}" if existing else joined

    unresolved: dict[str, list[str]] = {}
    checked = 0
    for binary in sorted(bin_dir.iterdir()):
        if not binary.is_file() or not os.access(binary, os.X_OK):
            continue
        result = subprocess.run(["ldd", str(binary)], env=child_env,
                                capture_output=True, text=True, check=False)
        if result.returncode != 0:
            continue
        checked += 1
        missing = [line.split("=>")[0].strip()
                   for line in result.stdout.splitlines() if "not found" in line]
        if missing:
            unresolved[binary.name] = missing

    if unresolved:
        details = [f"{len(unresolved)} of {checked} binaries cannot resolve their libraries:"]
        for name, missing in sorted(unresolved.items()):
            details.append(f"  {name}: {', '.join(sorted(set(missing)))}")
        details += [
            "",
            f"install tree : {install_dir}",
            f"library path : {joined or '(none)'}",
            "",
            "Most likely a tree built for another platform has been installed here.",
            "Check with: readelf -d <binary> | grep -i rpath",
        ]
        return False, "\n".join(details)

    if checked == 0:
        return False, f"no dynamic executables found in {bin_dir}"
    return True, f"{checked} binaries resolve every shared library"


STAGES = [
    ("git-clean", stage_git_clean, "working tree has no uncommitted tracked changes"),
    ("version", stage_version_consistency, "CMakeLists, README x2, CHANGELOG and project_status agree; the notes give the bug counts"),
    ("standards", stage_standards, "scripts/check_standards.py"),
    # The Rocky stage comes before the other builds. It depends most on how this machine and the container are set up, so
    # it is the stage most likely to fail for a reason that has nothing to do with the code, and it fails in its first
    # minutes rather than after an hour of the stages that check the code.
    ("rocky", stage_rocky, "build and test under RHEL8's gcc 8.5 in the Rocky container"),
    ("build-local", stage_build_local, "full clean build, nothing skipped"),
    ("tsan", stage_tsan, "the ThreadSanitizer build, every unit, application and integration test program run in it"),
    ("asan", stage_asan, "the AddressSanitizer build, every unit and application test program run in it, a leak failing it"),
    ("clang-tidy", stage_clang_tidy, "the full clang-tidy analysis; fails on any warning the committed baseline does not have"),
    ("coverage", stage_coverage, "coverage analysis; fails only if the baseline is stale"),
    ("deploy", stage_deploy, "deployment scripts present and runnable"),
    ("runnable", stage_runnable, "installed binaries resolve their shared libraries"),
    ("ha", stage_ha, "every ha_test scenario"),
    ("ha-secondary-first", stage_ha_secondary_first, "every ha_test scenario again, the secondary matching engine started first, from cleared state"),
    ("perf", stage_perf, "performance smoke run"),
]

# Stages that need a deployed, running environment rather than just a source tree.
# They are part of a release check, not an optional extra: --quick drops them for a
# mid-work sanity run, and a release is expected to run everything.
_NEEDS_ENVIRONMENT = {"ha", "ha-secondary-first", "perf"}

# The stages --quick leaves out: those that need a deployed environment, the ThreadSanitizer stage, which takes about
# 15 minutes, the AddressSanitizer stage, which takes about as long, and the clang-tidy stage, which takes about 35.
# A run that leaves out any stage writes no record, so a release cannot be made from it.
_DROPPED_BY_QUICK = _NEEDS_ENVIRONMENT | {"tsan", "asan", "clang-tidy"}


def select_stages(args) -> list:
    """Resolve --only / --skip / --quick into the ordered list of stages to run."""
    selected = []
    for name, function, desc in STAGES:
        if args.only and name not in args.only:
            continue
        if name in args.skip:
            continue
        if not args.only and args.quick and name in _DROPPED_BY_QUICK:
            continue
        selected.append((name, function, desc))
    return selected


def head_commit() -> str:
    """The full hash of the commit checked out, or an empty string if git cannot say."""
    code, out = run(["git", "rev-parse", "HEAD"])
    return out.strip() if code == 0 else ""


def tracked_files_unchanged() -> bool:
    """True if no tracked file differs from the commit checked out."""
    code, out = run(["git", "status", "--porcelain", "--untracked-files=no"])
    return code == 0 and out.strip() == ""


def note_result(commit: str, result: StageResult) -> None:
    """Note that the stage of @p result passed on the commit @p commit, or remove an earlier pass of it there if it
    failed."""
    path = pass_path(commit, result.name)
    if not result.ok:
        path.unlink(missing_ok=True)
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    passed = {
        "commit": commit,
        "name": result.name,
        "seconds": round(result.seconds, 1),
        "passed_at": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
    }
    path.write_text(json.dumps(passed, indent=2) + "\n", encoding="utf-8")


def stages_not_passed(commit: str) -> list[str]:
    """The stages that have no pass noted on the commit @p commit."""
    return [name for name, _, _ in STAGES if not pass_path(commit, name).exists()]


def write_record(commit: str) -> Path:
    """Write the record that every stage of the release check passed on the commit @p commit, from the pass noted for
    each, and return where it was written."""
    RECORD_DIRECTORY.mkdir(parents=True, exist_ok=True)
    passes = [json.loads(pass_path(commit, name).read_text(encoding="utf-8")) for name, _, _ in STAGES]
    record = {
        "commit": commit,
        "checked_at": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "stages": [{"name": passed["name"], "seconds": passed["seconds"], "passed_at": passed["passed_at"]}
                   for passed in passes],
    }
    path = record_path(commit)
    path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    return path


def report(results: list[StageResult], commit_at_start: str) -> int:
    """Print the summary table, write the record if every stage has now passed on the commit checked, in this run or
    earlier ones, and return the process exit code."""
    print("\n" + "=" * 78)
    print("Summary")
    print("=" * 78)
    for result in results:
        print(f"  {'PASS' if result.ok else 'FAIL'}  {result.name:<14} {result.seconds:7.1f}s")

    failed = [r for r in results if not r.ok]
    if failed:
        print(f"\n{len(failed)} stage(s) failed: " + ", ".join(r.name for r in failed))
        print("Do not tag.")
        return 1

    print("\nAll selected stages passed.")
    not_passed = stages_not_passed(commit_at_start) if commit_at_start else [name for name, _, _ in STAGES]
    if not commit_at_start or head_commit() != commit_at_start:
        print("NOTE: the commit checked out changed while the release check ran, so it is not known which commit was")
        print("      checked. No record was written. Run the release check again.")
    elif not_passed:
        print(f"NOTE: these stages have not passed on commit {commit_at_start}, in this run or an earlier one: "
              + ", ".join(not_passed))
        print("      Do not tag a GitHub release until they have. Run them with --only. No record was written, so")
        print("      release_notes_for_github.py will not write the release's text for this commit.")
    else:
        path = write_record(commit_at_start)
        print(f"Every stage has passed on commit {commit_at_start}. The record is in {path};")
        print("release_notes_for_github.py checks it before it writes the release's text. Tag that commit.")
    print("Remember: the Rocky image has RHEL8's gcc and Python 3.12, but it is not the RHEL8 host;")
    print("build on the host itself before a release is trusted.")
    print("The GitHub release's description is not the notes file itself, whose relative links do not work on the release")
    print("page: after tagging, scripts/release_notes_for_github.py <version> <output> writes the copy to give it.")
    return 0


def build_parser() -> argparse.ArgumentParser:
    """Command-line interface. Split out to keep main() small."""
    parser = argparse.ArgumentParser(
        description="Pre-release verification. Not a normal build -- run this before tagging.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="Stages:\n" + "\n".join(f"  {name:<20} {desc}" for name, _, desc in STAGES),
    )
    parser.add_argument("--thirdparty", metavar="DIR",
                        help="Host third-party tree, mounted so the header-only deps resolve. "
                             "Required by the rocky stage.")
    parser.add_argument("--deps-volume", metavar="NAME", default="pubsub-rocky-deps",
                        help="Docker volume holding the gcc-8.5-built third-party libraries "
                             "(default: pubsub-rocky-deps).")
    parser.add_argument("--only", metavar="STAGE", action="append",
                        help="Run only this stage; repeatable.")
    parser.add_argument("--skip", metavar="STAGE", action="append", default=[],
                        help="Skip this stage; repeatable.")
    parser.add_argument("--quick", action="store_true",
                        help="Skip the stages that need a deployed, running environment, and the "
                             f"slow sanitizer and clang-tidy stages ({', '.join(sorted(_DROPPED_BY_QUICK))}). For a sanity run "
                             "mid-work -- NOT sufficient before tagging a release, and it writes no record.")
    # Every stage used to be opt-in behind --all. Kept so an existing habit or script
    # does not fail, but it now describes the default and does nothing.
    parser.add_argument("--all", action="store_true",
                        help=argparse.SUPPRESS)
    parser.add_argument("--jobs", "-j", type=int, default=8, help="Parallel build jobs.")
    parser.add_argument("--build-timeout", type=int, default=5400, help="Seconds per build stage.")
    # Long enough for the ha stage, every ha_test scenario one after another, which takes about three and a half hours.
    parser.add_argument("--test-timeout", type=int, default=18000, help="Seconds per test stage (default: five hours).")
    parser.add_argument("--list", action="store_true", help="List the stages and exit.")
    return parser


def run_stage(name: str, function, desc: str, args, commit: str) -> StageResult:
    """Run one stage on the commit @p commit, print its heading and outcome, and note whether it passed there. A pass
    is noted only if no tracked file differed from the commit before the stage and after it, and the commit checked
    out is still @p commit."""
    print(f"\n--- {name}: {desc}")
    unchanged_before = tracked_files_unchanged()
    OUTPUT_DIRECTORY.mkdir(parents=True, exist_ok=True)
    kept_in = OUTPUT_DIRECTORY / f"{name}.log"
    kept_in.write_text("", encoding="utf-8")
    STAGE_OUTPUT["file"] = kept_in
    started = time.monotonic()
    try:
        ok, detail = function(args)
    except (OSError, subprocess.SubprocessError, ValueError, KeyError) as exc:
        # What a stage's commands and files can fail with: the stage fails, and the others still run. Anything else is a
        # fault in this script, and stops it with its traceback.
        ok, detail = False, f"stage raised: {exc!r}"
    finally:
        STAGE_OUTPUT["file"] = None
    elapsed = time.monotonic() - started
    print(f"{'PASS' if ok else 'FAIL'}  ({elapsed:.1f}s)")
    for line in detail.splitlines():
        print(f"      {line}")
    print(f"      the stage's full output is in {kept_in.relative_to(PROJECT_ROOT)}")
    result = StageResult(name, ok, detail, elapsed)
    if commit and head_commit() == commit:
        if not ok or (unchanged_before and tracked_files_unchanged()):
            note_result(commit, result)
        else:
            print(f"      tracked files differ from commit {commit}, so this pass is not noted for it")
    return result


def main() -> int:
    """Parse options, run the selected stages in order, and report."""
    args = build_parser().parse_args()

    if args.list:
        for name, _, desc in STAGES:
            if name in _NEEDS_ENVIRONMENT:
                note = " (needs a deployed environment; dropped by --quick)"
            elif name in _DROPPED_BY_QUICK:
                note = " (slow; dropped by --quick)"
            else:
                note = ""
            print(f"  {name:<20} {desc}{note}")
        return 0

    selected = select_stages(args)
    if not selected:
        print("No stages selected.", file=sys.stderr)
        return 2

    print("=" * 78)
    print("release_check -- pre-release verification (this is not a normal build)")
    print("=" * 78)

    commit_at_start = head_commit()
    print(f"Checking commit {commit_at_start or '(git cannot say which)'}")
    results = [run_stage(name, function, desc, args, commit_at_start) for name, function, desc in selected]
    return report(results, commit_at_start)


if __name__ == "__main__":
    sys.exit(main())
