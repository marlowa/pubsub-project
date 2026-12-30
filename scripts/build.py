#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""
Build script for pubsub_itc_fw_project
Supports normal builds, Valgrind-compatible builds, and Doxygen generation
"""

import signal
import argparse
import hashlib
import subprocess
import sys
import traceback
import os
import platform
import fnmatch
import re
import shutil
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

# How this platform is named, and the suffix its build products carry. Defined in target_platform.py because a release
# ships that file to scripts that do not ship with build.py.
from target_platform import known_platform_tags, platform_suffix, platform_tag


@dataclass(frozen=True)
class CMakeCompilerOptions:
    """Compiler selection and clang-tidy settings for CMake."""

    compiler: Optional[str] = None
    enable_clang_tidy: bool = False
    clang_tidy_fix_check: Optional[str] = None
    enable_include_check: bool = False


def _is_rhel8():
    try:
        text = Path('/etc/os-release').read_text(encoding='utf-8')
        lines = {l.split('=')[0]: l.split('=', 1)[1] for l in text.splitlines() if '=' in l}
        return lines.get('ID', '').strip('"') in ('rhel', 'rocky', 'centos') \
            and lines.get('VERSION_ID', '').strip('"').startswith('8')
    except OSError:
        return False


def artefact_belongs_to_this_platform(artefact_name):
    """Whether a release tarball was built for the platform running this code.

    A release artefact is not portable between them: a gcc-8.5 tree links against an
    older glibc and carries an RPATH naming the build machine's third-party tree.
    Deploying the wrong one produces binaries that die at startup with exit 127.

    Selecting "the newest tarball" cannot tell them apart, because the release
    directory is shared -- the Rocky container writes into a bind mount of the same
    repository, so its artefact lands beside the host's and is usually newer.

    @param[in] artefact_name File name, with or without the .tar.gz suffix.
    @return True if this artefact is for the current platform.
    """
    stem = artefact_name[:-len('.tar.gz')] if artefact_name.endswith('.tar.gz') else artefact_name
    tag = platform_tag()
    if tag:
        return stem.endswith(f"-{tag}")
    return not any(stem.endswith(f"-{other}") for other in known_platform_tags)


def run_check_standards(source_dir):
    """Run check_standards.py and abort the build if any violations are found."""
    script = source_dir / "scripts" / "check_standards.py"
    result = subprocess.run(
        [sys.executable, str(script)],
        cwd=source_dir,
        check=False,
        text=True,
    )
    if result.returncode != 0:
        print("\nERROR: coding-standard violations found. Fix them before building.", file=sys.stderr)
        sys.exit(result.returncode)
    print("\n✓ Coding standards check passed")


def run_pylint(source_dir):
    """Run pylint over all the Python in the project: first the three packages under python/ at 10.00/10, then every
    Python file under scripts/, db/ and python/ against the list of exceptions.

    Two invocations, at two standards, deliberately.

    The packages under python/ are the DSL code generator (dsl), the FIX dictionary generator (fix_dictionary) and the
    converter from a FIX data dictionary to DSL (dd_to_dsl). They are held at 10.00/10, style included: they are
    library code, they are read as much as run, and they are small enough for that to be free.

    Then scripts/check_pylint.py checks every Python file under scripts/, db/ and python/, with every pylint check
    on. That includes the three packages again, the tools under python/tools, and the tests under python/tests. Every
    message pylint reports fails the build, except those scripts/pylint_exceptions.toml lists, each with its reason;
    a message the list does not name, or a count past the one it allows, fails the build, and so does an entry pylint
    no longer reports, so that the list can only shrink. The files are found by searching the three directories
    rather than by a list of names, so that a new file is checked from the day it is added.
    """
    python_dir = source_dir / "python"
    run_command(
        [sys.executable, "-m", "pylint", f"--rcfile={source_dir / '.pylintrc'}", "dsl", "fix_dictionary", "dd_to_dsl"],
        cwd=python_dir,
        description="Running pylint on the Python packages dsl, fix_dictionary and dd_to_dsl under python/"
    )

    run_command(
        [sys.executable, str(source_dir / "scripts" / "check_pylint.py")],
        cwd=source_dir,
        description="Running pylint, every check on, on all the Python under scripts/, db/ and python/, "
                    "including the tests, against scripts/pylint_exceptions.toml",
    )

    print("\n✓ pylint passed")


def check_scripts_support_help(source_dir):
    """Every top-level script must answer --help without failing.

    Cheap, and it catches two things nothing else does. A script whose argparse setup throws
    only discovers it when someone runs it, which for release.py or deploy.py means at the
    worst possible moment. And --help is where a module docstring surfaces: perf_run.py
    carried its whole usage block in a triple-quoted string that was not the docstring at
    all, because a `from __future__` import preceded it, so `description=__doc__` passed
    None and --help showed nothing. Eleven scripts had the same fault.

    Running each one is safe only because --help exits before any of them does work, so that is
    checked too: a script's answer must begin with argparse's "usage:" line. Every script that can
    be run parses its arguments with argparse before doing anything (coding-rules-for-ai-chatbots.txt).
    A script that ignores its arguments does its work instead, and can still pass: trading_day_test.py
    run this way clears the installation's write-ahead logs and regions and starts the venue. A
    module with no `__main__` block, such as operator_requests.py, has nothing to run, prints nothing,
    and is let through.
    """
    scripts_dir = source_dir / "scripts"
    scripts = sorted(str(path.relative_to(source_dir)) for path in scripts_dir.glob("*.py"))
    print(f"\n=== Checking --help on {len(scripts)} top-level scripts ===")
    broken = []
    for name in scripts:
        try:
            # -S runs without site-packages, so only the standard library and the script's own
            # directory are importable. That is what makes this check mean the same thing on
            # every machine: without it a module-scope `import matplotlib` passes on a developer
            # host that happens to have matplotlib and fails only on the target that does not,
            # which is the wrong way round -- the target is where nobody is watching.
            result = subprocess.run([sys.executable, "-S", name, "--help"], cwd=source_dir,
                                    capture_output=True, timeout=60, check=False)
        except subprocess.TimeoutExpired:
            broken.append((name, "timed out -- does it do work before parsing arguments?"))
            continue
        said = result.stdout.decode(errors="replace")
        runnable = "__main__" in (source_dir / name).read_text(encoding="utf-8", errors="replace")
        if result.returncode == 0 and runnable and not said.lstrip().startswith("usage:"):
            broken.append((name, "--help did not print argparse's usage line, so the script may have done its work instead; "
                                 "parse the arguments with argparse before anything else"))
            continue
        if result.returncode != 0:
            detail = (result.stderr or result.stdout).decode(errors="replace").strip()
            last = detail.splitlines()[-1] if detail else f"exited {result.returncode}"
            # A missing optional package is no longer tolerated here, and that is the point.
            #
            # It used to be: the Rocky container has no matplotlib or psutil, and failing a C++
            # toolchain check because a visualisation library is absent would be the same
            # mistake as making Prometheus a dependency of starting the venue. But tolerating it
            # made the gate weakest on the machine that most needed it -- on a host without the
            # optional packages, those scripts were checked for nothing at all. That was
            # BUG-0044.
            #
            # Every script now imports its plotting stack lazily, at the point of use or after
            # arguments are parsed, so describing itself needs nothing beyond the standard
            # library. Failing here rather than skipping, and running under -S, is what stops
            # that decaying: a new module-scope `import matplotlib` breaks the build for
            # whoever adds it, rather than quietly disarming the check on a machine none of
            # them runs.
            broken.append((name, last))

    if broken:
        print("\nERROR: these scripts do not support --help:", file=sys.stderr)
        for name, why in broken:
            print(f"  {name}: {why}", file=sys.stderr)
        print("\n  A missing third-party module here means an import at module scope that",
              file=sys.stderr)
        print("  --help should not need. Import it lazily instead -- at the point of use, or",
              file=sys.stderr)
        print("  after parse_args() -- as the plot_*.py scripts do. See BUG-0044.",
              file=sys.stderr)
        sys.exit(1)
    print(f"\n\u2713 all {len(scripts)} scripts answer --help using only the standard library")


def run_documentation_checks(source_dir):
    """Check the documentation: that its links resolve and every document can be reached, that what it says about the
    code is still true, and that the bug list is consistent and every bug the repository cites has an entry.

    A checker nobody runs reports nothing, which reads exactly like a checker with nothing to report, so each runs on
    every build. They are cheap enough for that: each reads files and none builds anything.
    """
    print("\n=== Checking documentation ===")
    run_command(
        [sys.executable, "scripts/check_docs.py"],
        cwd=source_dir,
        description="Checking documentation links and reachability",
    )
    run_command(
        [sys.executable, "scripts/check_doc_claims.py"],
        cwd=source_dir,
        description="Checking what the documentation says about the code",
    )
    run_command(
        [sys.executable, "scripts/check_wording.py"],
        cwd=source_dir,
        description="Checking the documentation for wording that is not to be used",
    )
    run_command(
        [sys.executable, "scripts/check_shared_memory_failures.py"],
        cwd=source_dir,
        description="Checking that every combination of failures of shared memory has an answer",
    )
    run_command(
        [sys.executable, "scripts/check_bug_list.py"],
        cwd=source_dir,
        description="Checking the bug list, and every citation of a bug",
    )
    print("\n\u2713 Documentation checks passed")


def run_pytest(source_dir, build_dir=None):
    """Run the Python DSL test suite.

    PUBSUB_BUILD_DIR tells the pybind11 test harness where to compile its extension
    modules. They must not go under the system temp directory -- /tmp is mounted
    noexec on the RHEL8 target, so the module builds and then fails to dlopen -- and
    they must follow --build-dir so a container run does not write into the host's
    build tree.
    """
    python_dir = source_dir / "python"
    environment = dict(os.environ)
    if build_dir is not None:
        environment["PUBSUB_BUILD_DIR"] = str(Path(build_dir).resolve())
    # pytest's temporary directories go below the build tree, or tmp/ in the checkout, and never in the machine-wide
    # temporary directory (coding-rules-for-ai-chatbots.txt, "Where files are written"). pytest empties the directory it
    # is given at the start of each run, so it is one of its own.
    basetemp = (Path(build_dir).resolve() if build_dir is not None else source_dir / "tmp") / "pytest_dsl"
    run_command(
        [sys.executable, "-m", "pytest", "-q", f"--basetemp={basetemp}"],
        cwd=python_dir,
        env=environment,
        description="Running Python DSL test suite"
    )
    print("\n✓ Python tests passed")


def run_scripts_pytest(source_dir):
    """Run the tests for the scripts themselves, if any exist.

    Separate from run_pytest because that one runs the DSL suite from python/ with a build
    directory in its environment, which these neither need nor want. Skipped rather than
    failed when the directory is absent, since a checkout without it is not broken -- unlike
    the application test gate, where the binaries are known to exist and finding none means
    the glob is wrong.
    """
    tests_dir = source_dir / "scripts" / "tests"
    if not tests_dir.is_dir():
        print(f"NOTE: no script tests at {tests_dir} -- skipping")
        return

    # pytest's temporary directories go below tmp/ in the checkout, which git ignores, never in the machine-wide
    # temporary directory; see run_pytest.
    basetemp = source_dir / "tmp" / "pytest_scripts"
    run_command(
        [sys.executable, "-m", "pytest", "-q", f"--basetemp={basetemp}", str(tests_dir)],
        cwd=source_dir,
        description="Running script test suite"
    )
    print("\n\u2713 Script tests passed")


def check_tell_the_test_alone(source_dir, build_dir):
    """Build and test a copy of libraries/tell_the_test by itself, which is how people outside this project use it."""
    run_command(
        [sys.executable, str(source_dir / "scripts" / "check_tell_the_test.py"), "--build-dir", str(build_dir)],
        cwd=source_dir,
        description="Building and testing tell_the_test by itself"
    )
    print("\n\u2713 tell_the_test needs nothing else in this project")


def rewrite_tracefile_for_genhtml(raw_info, clean_info):
    """
    Rewrite gcovr's lcov tracefile into something genhtml renders honestly.

    Three corrections, each of which was producing a misleading report:

    1. gcovr embeds a per-line source checksum (the third DA field) and a VER
       line. lcov 1.14's genhtml recomputes the checksum differently and aborts.

    2. Every PUBSUB_LOG call site emits an FMT_COMPILE_STRING lambda that gcov
       records as a function and never marks executed -- measured 2026-07-26 as 144
       records, every one uncovered, because they are uncoverable by construction.
       They wreck the per-file function figures: OutboundConnectionManager.cpp read
       40.5% while all 17 of its real member functions were being called, and
       TimerHandler.cpp read 25.0% with 3 of 3 called. The log *lines* are already
       dropped by --exclude-lines-by-pattern; these are the same artefact at the
       same call sites, so removing them is consistency rather than generosity.

    3. gcovr's LF/LH and FNF/FNH summary counters disagree with the per-line and
       per-function records for template-heavy headers -- ThreadWithJoinTimeout.hpp
       claimed LF:1145 for a 196-line file whose records hold 64 lines. genhtml
       recomputes from the records, so its HTML was right, but anything reading the
       tracefile directly is misled. Recompute the counters from what survives.

    @param[in]  raw_info    Tracefile as gcovr wrote it.
    @param[out] clean_info  Tracefile to hand to genhtml.
    """
    da_line = re.compile(r'^DA:(\d+),(\d+)')
    function_line = re.compile(r'^(FN|FNDA):[^,]+,(.+)$')
    function_data_line = re.compile(r'^FNDA:(\d+),(.+)$')
    function_name_line = re.compile(r'^FN:\d+,(.+)$')

    output = []
    record = []

    def flush_record():
        """Emit one source-file record with its counters recomputed."""
        if not record:
            return
        line_hits = {}
        function_hits = {}
        for entry in record:
            match = da_line.match(entry)
            if match is not None:
                number = int(match.group(1))
                line_hits[number] = line_hits.get(number, 0) + int(match.group(2))
                continue
            match = function_name_line.match(entry)
            if match is not None:
                function_hits.setdefault(match.group(1), 0)
                continue
            match = function_data_line.match(entry)
            if match is not None:
                name = match.group(2)
                function_hits[name] = function_hits.get(name, 0) + int(match.group(1))
        for entry in record:
            if entry.startswith(("LF:", "LH:", "FNF:", "FNH:")):
                continue
            output.append(entry)
        output.append(f"FNF:{len(function_hits)}\n")
        output.append(f"FNH:{sum(1 for count in function_hits.values() if count > 0)}\n")
        output.append(f"LF:{len(line_hits)}\n")
        output.append(f"LH:{sum(1 for count in line_hits.values() if count > 0)}\n")
        record.clear()

    for line in raw_info.read_text(encoding="utf-8").splitlines(keepends=True):
        if line.startswith("VER:"):
            continue
        match = function_line.match(line.rstrip("\n"))
        if match is not None and "FMT_COMPILE_STRING" in match.group(2):
            continue
        if line.startswith("end_of_record"):
            flush_record()
            output.append(line)
            continue
        # Drop gcovr's DA checksum, keeping line number and hit count.
        record.append(re.sub(r'^(DA:\d+,\d+),.*$', r'\1', line.rstrip("\n")) + "\n"
                      if line.startswith("DA:") else line)
    flush_record()

    clean_info.write_text("".join(output), encoding="utf-8")

    lines_found = sum(int(entry[3:]) for entry in output if entry.startswith("LF:"))
    lines_hit = sum(int(entry[3:]) for entry in output if entry.startswith("LH:"))
    functions_found = sum(int(entry[4:]) for entry in output if entry.startswith("FNF:"))
    functions_hit = sum(int(entry[4:]) for entry in output if entry.startswith("FNH:"))
    return lines_found, lines_hit, functions_found, functions_hit


def remove_orphaned_target_directories(build_dir, source_dir):
    """Delete build-tree directories whose source directory no longer exists.

    CMake mirrors the source layout into the build tree, but never tidies up after a
    source directory is renamed or removed: the old target directory, its CMakeFiles/ and
    every .gcno inside it stay behind indefinitely. applications/binary_gateway/ was
    renamed to applications/binary_order_gateway/ and its build tree sat there afterwards.

    That is fatal to coverage specifically. gcovr searches the whole build tree for
    coverage data before the report-level --exclude filters are applied, so it finds the
    orphan's .gcno, finds no .gcda beside it, cannot resolve the compilation directory the
    notes record, and searches upward -- ending at / , where it cannot write .gcov files
    and aborts the entire run. The visible symptom is hundreds of "Could not open output
    file" lines naming standard library headers, which says nothing whatever about the
    cause.

    Deleting them is safe: with no source directory there is no target, so nothing in the
    current build can refer to these files. They are not rebuilt, only left behind.

    @param[in] build_dir  Build tree to tidy.
    @param[in] source_dir Source tree it mirrors.
    @return Number of directories removed.
    """
    removed = 0
    for cmake_files in sorted(build_dir.rglob("CMakeFiles")):
        if not cmake_files.is_dir():
            continue
        mirrored = cmake_files.parent
        if mirrored == build_dir:
            continue  # the build root mirrors the source root, which always exists
        relative = mirrored.relative_to(build_dir)
        if (source_dir / relative).is_dir():
            continue
        print(f"  removing orphaned build directory {relative} "
              f"(no {relative} in the source tree -- renamed or deleted)")
        shutil.rmtree(mirrored, ignore_errors=True)
        removed += 1
    return removed


def remove_orphaned_coverage_notes(build_dir, source_dir):
    """Delete the coverage notes, and the counts beside them, of source files that no longer exist.

    remove_orphaned_target_directories deals with a source directory that has gone. This deals with a source file that
    has gone from a directory that is still there: a file renamed, or moved to another library. Its .gcno file, the notes
    GCC wrote when it compiled the file, stays in its target's directory under CMakeFiles, and gcovr fails on it in the
    same way, because it cannot find the source the notes name.

    A .gcno file's path in the build tree gives the source file's path: the part after CMakeFiles/<target>.dir/ is the
    source's path relative to the directory the target is defined in, with ".gcno" added and with each ".." written
    "__". The source is in the source tree, or, for a file the build generates, in the build tree. A note whose source is
    in neither is deleted, with the .gcda file of counts beside it, if there is one.

    @param[in] build_dir  Build tree to tidy.
    @param[in] source_dir Source tree it was built from.
    @return Number of notes removed.
    """
    removed = 0
    for notes in sorted(build_dir.rglob("*.gcno")):
        parts = notes.relative_to(build_dir).parts
        if "CMakeFiles" not in parts:
            continue
        position = parts.index("CMakeFiles")
        if len(parts) < position + 3:
            continue
        defined_in = Path(*parts[:position])
        compiled = Path(*(".." if part == "__" else part for part in parts[position + 2:]))
        source_name = compiled.with_name(compiled.name.removesuffix(".gcno"))
        if (source_dir / defined_in / source_name).exists() or (build_dir / defined_in / source_name).exists():
            continue
        print(f"  removing coverage notes {notes.relative_to(build_dir)} (no {defined_in / source_name} -- renamed or deleted)")
        notes.unlink()
        notes.with_suffix(".gcda").unlink(missing_ok=True)
        removed += 1
    return removed


def generate_coverage_report(build_dir, source_dir):
    """Generate an HTML coverage report: gcovr captures, genhtml renders.

    RHEL8/Rocky 8 ship lcov 1.14, whose capture step (geninfo) rejects the
    lcov 2.x options the original pipeline used and produced an empty report.
    gcovr does the capture instead (pip-installable, no root, reads the same
    --coverage instrumentation) and emits an lcov tracefile; genhtml renders it.
    genhtml's rendering works fine on lcov 1.14 and gives the sortable, per-file
    "rich" HTML that gcovr's own HTML lacks -- the 1.14 limitation was only in
    capture, not rendering.

    gcovr embeds a per-line source checksum (third DA field) and a VER line that
    lcov 1.14's genhtml recomputes differently and rejects, so those are stripped
    before rendering.
    """
    print("\n============================================================")
    print("Generating code coverage report (gcovr capture + genhtml)")

    # Before gcovr searches the tree, not after: an orphan left by a renamed source
    # directory aborts the whole capture, and the report-level excludes come too late to
    # prevent it. See remove_orphaned_target_directories and remove_orphaned_coverage_notes.
    remove_orphaned_target_directories(build_dir, source_dir)
    remove_orphaned_coverage_notes(build_dir, source_dir)
    print("============================================================")

    raw_info = build_dir / "coverage.raw.info"
    clean_info = build_dir / "coverage.info"
    html_dir = build_dir / "coverage_html"
    html_dir.mkdir(parents=True, exist_ok=True)

    # Coverage focus is the libraries. Drop third-party code, the applications
    # (examples, tested ad-hoc), tests, test helpers, and generated code under the
    # build directory. gcovr matches --exclude against the path relative to --root
    # (gcovr 8.6+), so a leading ".*/" misses a top-level directory like
    # applications/; "(.*/)?NAME/.*" matches whether the directory is at the root,
    # nested, or given as an absolute path (older gcovr matched absolute).
    excludes = [
        r"(.*/)?" + re.escape(build_dir.name) + r"/.*",
        r"(.*/)?thirdparty/.*",
        r"(.*/)?applications/.*",
        r"(.*/)?tests/.*",
        r"(.*/)?tests_common/.*",
        r"(.*/)?integration_tests/.*",
        # Pure Quill wrapper macros/templates: every logging call instantiates
        # hundreds of template functions here that gcovr counts as uncovered
        # "functions", crushing the function-coverage figure. It carries no
        # testable logic of its own, so exclude it from the denominator.
        r"(.*/)?LoggingMacros\.hpp",
        # Benchmark and bench-harness mains. These are main() functions of
        # standalone performance executables, never run by the test suites, so they
        # sit permanently at 0% and only depress the figure -- same reasoning as
        # tests/ and applications/ above.
        r"(.*/)?performance/.*",
    ]

    # Prefer the gcovr executable on PATH (e.g. a pipx/user install) so the report
    # does not depend on gcovr being importable by whichever Python runs build.py.
    # Fall back to `python -m gcovr` only when no executable is found.
    gcovr_executable = shutil.which("gcovr")
    gcovr_command = [gcovr_executable] if gcovr_executable is not None else [sys.executable, "-m", "gcovr"]

    cmd = gcovr_command + [
        "--root", str(source_dir),
        str(build_dir),
        # Match the old lcov --omit-lines: drop log macros and bare string lines.
        "--exclude-lines-by-pattern", r'PUBSUB_LOG|^\s+"[^"]*"',
        "--exclude-throw-branches",
        "--exclude-unreachable-branches",
        # gcovr takes a line counted more than a threshold of times, 2^32 unless told otherwise, to be a corrupt count
        # from gcov (gcc bug 68080) and stops, writing no report. Some counts here are real and pass 2^32: all_zero in
        # WalEntryChecks.hpp checks the unwritten end of a WAL segment one byte at a time, and the tests write and read
        # many large segments, so its loop was counted 9,906,879,382 times in the coverage run of 21 November 2026.
        # The threshold is raised to 2^40, about 1.1 trillion, rather than the error turned into a warning: a count
        # gcovr warns about and ignores is recorded as zero, so the report would show that loop as never run. A corrupt
        # count from that bug is a counter that has wrapped round, near 2^64, and is still caught.
        "--gcov-suspicious-hits-threshold", str(2**40),
        "--lcov", str(raw_info),
    ]
    for pattern in excludes:
        cmd += ["--exclude", pattern]

    run_command(cmd, description="Capturing coverage with gcovr")

    lines_found, lines_hit, functions_found, functions_hit = rewrite_tracefile_for_genhtml(raw_info, clean_info)
    # gcovr's own --print-summary counts each template instantiation as separate
    # lines, so it reports a different (larger) denominator than the rendered
    # report. Print what the HTML shows, so there is one number to quote.
    print(f"  lines     {lines_hit}/{lines_found} = {100.0 * lines_hit / lines_found:.1f}%")
    print(f"  functions {functions_hit}/{functions_found} = {100.0 * functions_hit / functions_found:.1f}%")

    run_command(
        [
            "genhtml", str(clean_info),
            "--output-directory", str(html_dir),
            "--legend",
            # Strip the repo root so genhtml groups by libraries/... instead of
            # rendering divergent trees (e.g. scram_crypto) from the filesystem root.
            "--prefix", str(source_dir),
            "--title", "pubsub_itc_fw Code Coverage",
        ],
        description="Rendering HTML with genhtml",
    )

    print("\n✓ Coverage report generated:")
    print(f"  {html_dir}/index.html")

def run_command(cmd, cwd=None, description=None, env=None, quiet=False, *, stdin_text=None):
    """Run a shell command, streaming output in real time while capturing it.

    On failure, prints the captured output (quiet mode) or the last 30 lines
    (non-quiet mode, where the full output already streamed to the terminal)
    inside the error banner so the cause is clearly visible.

    @param[in] stdin_text Text piped to the command's stdin, for tools configured that
                          way (doxygen reads its configuration from stdin as "doxygen -").
    """
    if description:
        print(f"\n{'='*60}")
        print(f"{description}")
        print(f"{'='*60}")

    print(f"Running: {' '.join(cmd) if isinstance(cmd, list) else cmd}")
    sys.stdout.flush()

    lines = []
    with subprocess.Popen(
        cmd,
        cwd=cwd,
        shell=isinstance(cmd, str),
        env=env,
        stdin=subprocess.PIPE if stdin_text is not None else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        bufsize=1,
    ) as process:
        if stdin_text is not None:
            process.stdin.write(stdin_text)
            process.stdin.close()
        for line in process.stdout:
            if not quiet:
                sys.stdout.write(line)
                sys.stdout.flush()
            lines.append(line)
        process.wait()

    if process.returncode != 0:
        sys.stdout.flush()
        step = description or (cmd[0] if isinstance(cmd, list) else str(cmd))
        print(f"\n{'='*60}", file=sys.stderr)
        if process.returncode < 0:
            try:
                sig_name = signal.Signals(-process.returncode).name
                print(f"ERROR: '{step}' killed by signal {sig_name} ({-process.returncode})", file=sys.stderr)
            except ValueError:
                print(f"ERROR: '{step}' killed by signal {-process.returncode}", file=sys.stderr)
        else:
            print(f"ERROR: '{step}' failed with exit code {process.returncode}", file=sys.stderr)
        if quiet:
            if lines:
                print("--- output ---", file=sys.stderr)
                sys.stderr.write(''.join(lines))
        else:
            tail = lines[-30:]
            if tail:
                print("--- last 30 lines ---", file=sys.stderr)
                sys.stderr.write(''.join(tail))
        print(f"{'='*60}", file=sys.stderr)
        sys.stderr.flush()
        sys.exit(process.returncode)

    return process


def run_command_to_log(cmd, cwd, description, log_file, *, stdin_text=None):
    """Run a command and write its complete output to @p log_file."""
    print(f"\n{'='*60}")
    print(f"{description}")
    print(f"{'='*60}")
    print(f"Running: {' '.join(cmd) if isinstance(cmd, list) else cmd}")
    sys.stdout.flush()

    log_path = Path(log_file)
    log_path.parent.mkdir(parents=True, exist_ok=True)
    with log_path.open("w", encoding="utf-8") as output_file:
        with subprocess.Popen(
            cmd,
            cwd=cwd,
            stdin=subprocess.PIPE if stdin_text is not None else None,
            stdout=output_file,
            stderr=subprocess.STDOUT,
            text=True,
        ) as process:
            if stdin_text is not None:
                process.stdin.write(stdin_text)
                process.stdin.close()
            process.wait()

    if process.returncode != 0:
        print(f"\n{'='*60}", file=sys.stderr)
        if process.returncode < 0:
            try:
                sig_name = signal.Signals(-process.returncode).name
                print(f"ERROR: '{description}' killed by signal {sig_name} ({-process.returncode})", file=sys.stderr)
            except ValueError:
                print(f"ERROR: '{description}' killed by signal {-process.returncode}", file=sys.stderr)
        else:
            print(f"ERROR: '{description}' failed with exit code {process.returncode}", file=sys.stderr)
        print(f"Full output is in {log_path}", file=sys.stderr)
        print(f"{'='*60}", file=sys.stderr)
        sys.stderr.flush()
        sys.exit(process.returncode)

    return process


def check_environment_variables():
    """Verify required environment variables are set"""
    required_vars = [
        'THIRDPARTY_DIR',
        'FMT_VERSION',
        'QUILL_VERSION',
        'ARGPARSE_VERSION',
        'GOOGLETEST_VERSION',
        'ROBINMAP_VERSION',
        'PROMETHEUS_VERSION',
        'CPPTRACE_VERSION',
        'RDKAFKA_VERSION',
    ]

    missing = [var for var in required_vars if var not in os.environ]

    if missing:
        print("ERROR: Missing required environment variables:", file=sys.stderr)
        for var in missing:
            print(f"  - {var}", file=sys.stderr)
        sys.exit(1)


def run_doxygen(source_dir, build_dir=None):
    """Run Doxygen to generate documentation.

    Doxyfile hardcodes OUTPUT_DIRECTORY = build/docs, which ignores --build-dir and so
    writes a Rocky container's docs over the host's. Rather than edit the Doxyfile --
    which would break a plain `doxygen Doxyfile` run by hand -- the config is piped in
    with an override appended. In a Doxygen config the last assignment of a key wins.
    """
    doxyfile = source_dir / "Doxyfile"

    if not doxyfile.exists():
        print(f"ERROR: Doxyfile not found at {doxyfile}", file=sys.stderr)
        print("Please create a Doxyfile in your project root", file=sys.stderr)
        sys.exit(1)

    configuration = doxyfile.read_text()
    if build_dir is not None:
        configuration += f"\nOUTPUT_DIRECTORY = {Path(build_dir).resolve() / 'docs'}\n"

    doxygen_log = (Path(build_dir) if build_dir is not None else source_dir / "build").resolve()
    doxygen_log /= "doxygen-log.txt"
    print(f"Doxygen output is being written to {doxygen_log}")

    run_command_to_log(
        ["doxygen", "-"],
        source_dir,
        "Generating Doxygen documentation",
        doxygen_log,
        stdin_text=configuration,
    )

    print("\n✓ Doxygen documentation generated successfully")


def configure_cmake(build_dir, source_dir, enable_valgrind=False, enable_coverage=False,
                    enable_asan=False, *, enable_tsan=False, install_dir=None,
                    enable_doxygen=True, enable_tla_pages=True, debug=False, compiler_options=None):
    """Runs cmake to configure @p build_dir from @p source_dir with the options given, each passed explicitly, ON or OFF,
    so that a setting left in the cache by an earlier configuration cannot carry over."""
    cmake_args = [
        "cmake",
        str(source_dir)
    ]

    cmake_args.append(f"-DCMAKE_BUILD_TYPE={'Debug' if debug else 'Release'}")
    # Always explicit because CMake cache entries persist. Passing only the OFF case
    # would leave either feature disabled after its skip flag was removed.
    cmake_args.append(f"-DENABLE_DOXYGEN={'ON' if enable_doxygen else 'OFF'}")
    cmake_args.append(f"-DENABLE_TLA_PAGES={'ON' if enable_tla_pages else 'OFF'}")
    if compiler_options is None:
        compiler_options = CMakeCompilerOptions()
    cmake_args.append(f"-DENABLE_CLANG_TIDY={'ON' if compiler_options.enable_clang_tidy else 'OFF'}")
    cmake_args.append(f"-DCLANG_TIDY_FIX_CHECK={compiler_options.clang_tidy_fix_check or ''}")
    cmake_args.append(f"-DENABLE_INCLUDE_CHECK={'ON' if compiler_options.enable_include_check else 'OFF'}")
    if install_dir is not None:
        cmake_args.append(f"-DCMAKE_INSTALL_PREFIX={install_dir}")
    if compiler_options.compiler is not None:
        cmake_args.append(f"-DCMAKE_C_COMPILER={compiler_options.compiler}")
        cmake_args.append(f"-DCMAKE_CXX_COMPILER={cxx_compiler_for(compiler_options.compiler)}")
        print(f"NOTE: Building with {compiler_options.compiler} and {cxx_compiler_for(compiler_options.compiler)}")
    if enable_valgrind:
        cmake_args.append("-DENABLE_VALGRIND=ON")
        print("NOTE: Building with Valgrind compatibility")
        print("  - Lock-free optimizations disabled (-mcx16 -march=x86-64-v2)")
        print("  - USING_VALGRIND macro defined")

    if enable_coverage:
        cmake_args.append("-DENABLE_COVERAGE=ON")

    if enable_asan:
        cmake_args.append("-DENABLE_ASAN=ON")
        print("NOTE: Building with AddressSanitizer")
        print("  - Link with -fsanitize=address")

    if enable_tsan:
        cmake_args.append("-DENABLE_TSAN=ON")
        print("NOTE: Building with ThreadSanitizer")
        print("  - Lock-free optimizations disabled (-mcx16 -march=x86-64-v2)")
        print("  - Link with -fsanitize=thread")

    run_command(cmake_args, cwd=build_dir, description="Configuring CMake")


def keep_going_arguments(build_dir):
    """
    The arguments that make the build tool carry on past a failed file and build everything else it can.

    cmake --build passes anything after "--" to the build tool, and make and Ninja spell this differently:
    make takes -k, and Ninja takes -k with the number of failures to allow, where 0 means no limit. The
    generator is read from the build directory's CMake cache, because that is the tool that will run.

    @param[in] build_dir Configured build tree.
    @return The arguments to append to the cmake --build command, starting with "--".
    """
    generator = ""
    cache = Path(build_dir) / "CMakeCache.txt"
    if cache.is_file():
        for line in cache.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("CMAKE_GENERATOR:INTERNAL="):
                generator = line.split("=", 1)[1]
                break
    if "Ninja" in generator:
        return ["--", "-k", "0"]
    return ["--", "-k"]


def cxx_compiler_for(compiler):
    """
    The C++ compiler that goes with a C compiler named on the command line.

    @param[in] compiler A C compiler such as clang-14 or gcc-13, with the version suffix the distribution gives it.
    @return The matching C++ compiler, such as clang++-14 or g++-13.
    """
    for c_name, cxx_name in (("clang", "clang++"), ("gcc", "g++")):
        if compiler.startswith(c_name):
            return cxx_name + compiler[len(c_name):]
    print(f"ERROR: --compiler {compiler}: expected a name starting clang or gcc, such as clang-14", file=sys.stderr)
    sys.exit(1)


def compiler_options_for_args(args):
    """Select Clang by default for clang-tidy, while respecting an explicit Clang version."""
    compiler = args.compiler
    clang_tidy_requested = clang_tidy_enabled(args)
    if clang_tidy_requested:
        if compiler is not None and not compiler.startswith("clang"):
            option = "--clang-tidy-fix" if getattr(args, "clang_tidy_fix", None) is not None else "--clang-tidy"
            raise SystemExit(f"{option} requires a Clang compiler, but --compiler selected {compiler}")
        compiler = compiler or "clang"
    return CMakeCompilerOptions(
        compiler=compiler,
        enable_clang_tidy=clang_tidy_requested,
        clang_tidy_fix_check=getattr(args, "clang_tidy_fix", None),
        enable_include_check=include_check_wanted(args, clang_tidy_requested),
    )


# misc-include-cleaner, the one check the include check runs, first came with clang-tidy 17.
INCLUDE_CHECK_LOWEST_CLANG_TIDY_VERSION = 17


def clang_tidy_major_version():
    """The major version of the clang-tidy on the PATH, or None when there is none or its version cannot be read."""
    executable = shutil.which("clang-tidy")
    if executable is None:
        return None
    try:
        result = subprocess.run([executable, "--version"], capture_output=True, text=True, check=False, timeout=30)
    except (OSError, subprocess.TimeoutExpired):
        return None
    match = re.search(r"version (\d+)", result.stdout)
    return int(match.group(1)) if match else None


def include_check_wanted(args, clang_tidy_requested):
    """Whether to check, as each C++ file is compiled, that it includes each header it uses and none it does not.

    It is on unless --no-include-check is given, with three exceptions. A clang-tidy build runs the same check among all
    the others. The coverage, AddressSanitizer and ThreadSanitizer builds compile the same files as the ordinary build,
    which checks them, and the coverage build passes options that only GCC understands. And a machine without clang-tidy
    17 or later cannot run the check, so the build goes on without it and says so."""
    if getattr(args, "no_include_check", False) or clang_tidy_requested:
        return False
    if getattr(args, "coverage", False) or getattr(args, "asan", False) or getattr(args, "tsan", False):
        return False
    version = clang_tidy_major_version()
    if version is None or version < INCLUDE_CHECK_LOWEST_CLANG_TIDY_VERSION:
        found = "no clang-tidy was found" if version is None else f"the clang-tidy found is version {version}"
        print(f"NOTE: the include check is skipped: it needs clang-tidy {INCLUDE_CHECK_LOWEST_CLANG_TIDY_VERSION} "
              f"or later, and {found}")
        return False
    return True


def clang_tidy_enabled(args):
    """Return whether either clang-tidy command-line mode was selected."""
    return getattr(args, "clang_tidy", False) or getattr(args, "clang_tidy_fix", None) is not None


def clang_tidy_fix_option_error(args):
    """Return a command-line error when clang-tidy fix mode is invalid."""
    check_names = getattr(args, "clang_tidy_fix", None)
    if check_names is None:
        return None
    if args.no_cpp or args.doxygen_only:
        return "--clang-tidy-fix cannot be combined with --no-cpp or --doxygen-only"
    if not re.fullmatch(r"[A-Za-z0-9_.-]+(?:,[A-Za-z0-9_.-]+)*", check_names):
        return "--clang-tidy-fix requires exact clang-tidy check names, optionally comma-separated"
    ignored_check_file = Path(__file__).resolve().parent.parent / "ignore-checks.txt"
    ignored_checks = []
    for line in ignored_check_file.read_text(encoding="utf-8").splitlines():
        ignored_check = line.strip()
        if ignored_check and not ignored_check.startswith("#"):
            ignored_checks.append(ignored_check.lstrip("-"))
    for check_name in check_names.split(","):
        for ignored_check in ignored_checks:
            if fnmatch.fnmatchcase(check_name, ignored_check):
                return (
                    f"--clang-tidy-fix check '{check_name}' is excluded by "
                    f"ignore-checks.txt pattern '{ignored_check}'"
                )
    return None


def build_project(build_dir, jobs=None, verbose=False, keep_going=False):
    """Build the project using cmake --build (works with make and ninja)"""
    if jobs is None:
        jobs = 4

    cmd = ["cmake", "--build", str(build_dir), "--parallel", str(jobs)]
    if verbose:
        cmd.append("--verbose")
    if keep_going:
        # Every file that can be compiled is compiled, so one build reports every error rather than the first.
        cmd.extend(keep_going_arguments(build_dir))

    run_command(
        cmd,
        description=f"Building project (using {jobs} parallel jobs)"
    )

    print("\n✓ Build completed successfully")


def cpp_source_file_hashes(source_dir, build_dir):
    """Return hashes for project C and C++ source and header files outside the build tree."""
    result = subprocess.run(
        ["git", "ls-files", "--cached", "--others", "--exclude-standard", "-z"],
        cwd=source_dir,
        check=False,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    if result.returncode != 0:
        detail = result.stderr.decode("utf-8", errors="replace").strip()
        print(f"ERROR: could not list C++ source files for clang-format: {detail}", file=sys.stderr)
        sys.exit(result.returncode)

    extensions = {".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"}
    source_root = source_dir.resolve()
    build_root = build_dir.resolve()
    source_hashes = {}
    for encoded_path in result.stdout.split(b"\0"):
        if not encoded_path:
            continue
        relative_path = Path(os.fsdecode(encoded_path))
        if relative_path.suffix.lower() not in extensions or "CMakeFiles" in relative_path.parts:
            continue
        source_path = (source_root / relative_path).resolve()
        if not source_path.is_file():
            continue
        if build_root != source_root:
            try:
                source_path.relative_to(build_root)
            except ValueError:
                pass
            else:
                continue
        source_hashes[source_path] = hashlib.sha256(source_path.read_bytes()).digest()
    return source_hashes


def changed_cpp_source_files(original_hashes, current_hashes):
    """Return existing C++ source and header files whose contents have changed."""
    return sorted(
        path for path, original_hash in original_hashes.items()
        if path in current_hashes and current_hashes[path] != original_hash
    )


def clang_format_executable(source_dir):
    """Find clang-format using the same overrides as the pre-commit hook."""
    configured_binary = os.environ.get("CLANG_FORMAT", "").strip()
    if not configured_binary:
        result = subprocess.run(
            ["git", "config", "--get", "clangFormat.binary"],
            cwd=source_dir,
            check=False,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        if result.returncode == 0:
            configured_binary = result.stdout.strip()

    binary = configured_binary or "clang-format"
    executable = shutil.which(binary)
    if executable is None:
        print(
            f"ERROR: clang-format ('{binary}') was not found. Install the pinned version with "
            "'pip install -e python[dev]' or set CLANG_FORMAT.",
            file=sys.stderr,
        )
        sys.exit(1)
    return executable


def format_clang_tidy_modified_files(source_dir, build_dir, original_hashes):
    """Format only C++ files whose contents changed during the clang-tidy build."""
    current_hashes = cpp_source_file_hashes(source_dir, build_dir)
    modified_files = changed_cpp_source_files(original_hashes, current_hashes)
    if not modified_files:
        print("NOTE: clang-tidy changed no C++ files; skipping clang-format.")
        return

    command = [clang_format_executable(source_dir), "--style=file", "-i"]
    command.extend(str(path) for path in modified_files)
    file_word = "file" if len(modified_files) == 1 else "files"
    run_command(
        command,
        cwd=source_dir,
        description=f"Formatting {len(modified_files)} C++ {file_word} changed by clang-tidy",
    )


def build_project_for_args(build_dir, args, source_dir=None):
    """Run the CMake build, format clang-tidy edits, and report the clang-tidy duration."""
    clang_tidy_requested = clang_tidy_enabled(args)
    fix_mode = getattr(args, "clang_tidy_fix", None) is not None
    source_dir = source_dir or Path(__file__).resolve().parent.parent
    original_hashes = cpp_source_file_hashes(source_dir, build_dir) if fix_mode else None
    keep_going = args.keep_going or clang_tidy_requested
    started_at = time.monotonic() if clang_tidy_requested else None
    if clang_tidy_requested:
        print("NOTE: CMake keep-going is enabled for this clang-tidy run.")
    build_error = None
    try:
        build_project(build_dir, jobs=args.jobs, verbose=args.verbose, keep_going=keep_going)
    except SystemExit as error:
        build_error = error
        if started_at is not None:
            elapsed_seconds = time.monotonic() - started_at
            print(
                f"\nclang-tidy CMake run ended after {elapsed_seconds:.1f} seconds "
                f"with exit code {error.code}.",
                file=sys.stderr,
            )
    else:
        if started_at is not None:
            elapsed_seconds = time.monotonic() - started_at
            print(f"\n✓ clang-tidy CMake run completed in {elapsed_seconds:.1f} seconds.")

    format_error = None
    if fix_mode:
        try:
            format_clang_tidy_modified_files(source_dir, build_dir, original_hashes)
        except SystemExit as error:
            format_error = error

    if build_error is not None:
        if format_error is not None:
            print(
                f"ERROR: clang-format also failed with exit code {format_error.code}.",
                file=sys.stderr,
            )
        raise build_error
    if format_error is not None:
        raise format_error


def test_environment(build_dir):
    """
    Environment for running a test binary against the library just built.

    The test binaries carry a RUNPATH pointing at the build tree, but an
    LD_LIBRARY_PATH set in the surrounding environment takes precedence over
    RUNPATH, and the developer profile points it at installed/lib.  Since the
    install step runs after the tests, that silently tests the *previous* build's
    library: a change to a library .cpp could be validated against the old .so and
    pass.  Prepending the build tree makes the freshly built library win.

    PUBSUB_TEST_SCRATCH_DIR is where tests put files they need on disk.  It must be
    real disk: /dev/shm is tmpfs, which has no journal and no block allocation, so a
    test asserting anything about filesystem behaviour there cannot fail (BUG-0070's
    regression test was written that way and proved nothing).  /tmp is shared with
    the rest of the machine and is mounted noexec on the RHEL8 target.
    """
    env = os.environ.copy()
    build_library_dir = str((build_dir / "libraries" / "pubsub_itc_fw").resolve())
    existing = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = f"{build_library_dir}:{existing}" if existing else build_library_dir

    scratch_dir = (build_dir / "test_scratch").resolve()
    scratch_dir.mkdir(parents=True, exist_ok=True)
    env["PUBSUB_TEST_SCRATCH_DIR"] = str(scratch_dir)
    return env


def flavour_suffix(args):
    """
    Directory suffix naming this build's flavour (its instrumentation, Debug or its compiler), or "" for a plain build.

    The single place the flavour is decided, because the build directory and the staging
    directory must agree about it. They were derived separately once, and only the staging
    one was automatic: a coverage build whose caller forgot --build-dir put -O0 --coverage
    -fno-inline objects straight into build/, on top of the plain build's, while dutifully
    staging them to installed-coverage/.

    @param[in] args Parsed command-line arguments.
    @return Suffix beginning with "-", or an empty string.
    """
    flavours = []
    if args.coverage:
        flavours.append("coverage")
    if args.asan:
        flavours.append("asan")
    if args.tsan:
        flavours.append("tsan")
    if args.valgrind:
        flavours.append("valgrind")
    if args.debug:
        # Not instrumented, but as unlike the release build in speed, so it must not replace the programs the venue is run from.
        flavours.append("debug")
    if clang_tidy_enabled(args):
        flavours.append("clang-tidy")
        if not args.compiler:
            flavours.append("clang")
    if args.compiler:
        # CMake keeps the compiler in the build directory's cache and will not change it there, and objects from two
        # compilers must not be mixed, so another compiler means another build directory and another staging directory.
        flavours.append(args.compiler)
    tag = platform_tag()
    if tag:
        flavours.append(tag)
    return "-" + "-".join(flavours) if flavours else ""


def install_directory_name(args):
    """
    Name of the staging directory, or None when this build does not install.

    The plain build stages into "installed". Debug builds, and builds with a different compiler or
    instrumentation, stage into "installed-<flavour>".

    @param[in] args Parsed command-line arguments.
    @return Directory name, relative to the project root, or None.
    """
    if clang_tidy_enabled(args):
        return None
    return "installed" + flavour_suffix(args)


def staging_directory(source_dir, args):
    """Return the resolved staging directory, or None when no install is needed."""
    directory_name = install_directory_name(args)
    if directory_name is None:
        return None
    return (source_dir / directory_name).resolve()


def build_directory_name(args):
    """
    Name of the build directory for this build variant.

    This is about time and hygiene, NOT correctness. Sharing one directory between
    flavours is already known to be correct here: every object rule carries flags.make as
    a prerequisite, so changing flavour changes that file and every object is rebuilt.
    That was measured on 2026-07-26 and is written up in docs/orientation/building.md -- do not
    justify this function by claiming a mixture of instrumented and plain objects, which
    is the plausible-sounding thing that does not actually happen.

    What it buys is that forgetting the flag no longer costs anything. Before, a coverage
    build without --build-dir correctly rebuilt every object in build/ as instrumented,
    and the next plain build correctly rebuilt them all back -- two full rebuilds, for a
    mistake with no visible symptom. Per-flavour directories keep each flavour's objects
    warm, which is exactly the use docs/orientation/building.md already recommends --build-dir for;
    this only makes it the default rather than something to remember.

    Only used when the caller did not name a directory. An explicit --build-dir is obeyed
    verbatim, because callers that pass one are separating builds on an axis this function
    knows nothing about -- release_check.py uses build-rocky for its container run.

    @param[in] args Parsed command-line arguments.
    @return Directory name, relative to the project root.
    """
    return "build" + flavour_suffix(args)


def install_directory_notice(staging_dir):
    """Explain a non-default staging directory, and how to use it deliberately."""
    print(f"NOTE: this build is staged to {staging_dir.name}/ instead of installed/")
    if staging_dir.name == "installed" + platform_suffix():
        # Only the platform differs. devenv.py and deploy.py give the relative install directory of the environment
        # file the same suffix on this platform (target_platform.environment_path), so they find this tree unaided.
        print(f"  {staging_dir.name}/ is this platform's staging directory, kept apart from the development host's installed/,")
        print("  and devenv.py and deploy.py use it on this platform without being told to.")
        return
    print("  installed/ is left untouched so devenv.py, perf_run.py, ha_test.py and the")
    print("  standalone test scripts keep loading the release libraries.     This matters")
    print("  because LD_LIBRARY_PATH points at installed/lib and takes precedence over the")
    print("  binaries' RUNPATH, so another build's library installed there would silently ")
    print("  become what every other tool loads -- a perf_run.py after a coverage build")
    print("  would report figures with no indication that they are meaningless.")
    print(f"  To run the system from this build, name this prefix: ./scripts/perf_run.py {staging_dir.name}")
    # devenv.py adds this platform's suffix to a relative install directory itself, so the name to write in the
    # environment file is the staging directory's name without it.
    name_in_environment_file = staging_dir.name
    if platform_suffix() and name_in_environment_file.endswith(platform_suffix()):
        name_in_environment_file = name_in_environment_file[:-len(platform_suffix())]
    print(f"  or ./scripts/ha_test.py --scenario N {staging_dir.name}.  devenv.py takes it from the")
    print(f"  env TOML instead: copy environments/dev.toml and set install_dir = \"{name_in_environment_file}\".")


def build_directory_notice(args, build_dir):
    """Explain why a build variant has a separate build directory."""
    if args.build_dir is not None or build_dir.name == "build":
        return
    print(f"NOTE: this build uses {build_dir.name}/ instead of build/")
    if args.compiler or clang_tidy_enabled(args):
        print("  CMake caches the compiler in the build directory, so this build needs its own tree.")
    else:
        print("  Sharing build/ would still be correct; CMake rebuilds objects when the build settings change.")
        print("  Keeping a separate directory lets each build variant reuse its own objects.")
    print("  Pass --build-dir explicitly to override this.")


def test_command(test_binary, use_tsan):
    """The command that runs a test program.

    In the ThreadSanitizer build every test program is run under `setarch <machine> -R`, which turns address
    randomisation off for that one program and changes nothing for the rest of the machine. ThreadSanitizer divides the
    address space into fixed areas and stops before main, with "unexpected memory mapping", if the kernel has loaded the
    program outside the area it expects. How widely the kernel randomises load addresses is set when the kernel is built,
    by CONFIG_ARCH_MMAP_RND_BITS. The Linux default is 28, which the ThreadSanitizer runtimes of GCC 8 and GCC 13 work
    with; some distributions use 32, the most x86-64 allows, and with that most programs stop. The kernels of RHEL 8 and
    RHEL 9 use 28 and Ubuntu's use 32, and an administrator can change the value in force with sysctl vm.mmap_rnd_bits.
    Turning randomisation off always works, so it is done whatever the machine, and the run does not depend on how the
    machine running it is configured."""
    if use_tsan:
        return ["setarch", platform.machine(), "-R", str(test_binary)]
    return [str(test_binary)]


def test_environment_for(build_dir, use_tsan, tsan_suppressions):
    """The environment a test program runs in: test_environment(), plus the ThreadSanitizer suppressions file if one was
    given with --tsan-suppressions. ThreadSanitizer reads its suppressions from TSAN_OPTIONS, not from the command line."""
    env = test_environment(build_dir)
    if use_tsan and tsan_suppressions is not None:
        suppressions_path = Path(tsan_suppressions).resolve()
        if not suppressions_path.exists():
            print(f"WARNING: TSan suppressions file not found: {suppressions_path}", file=sys.stderr)
        else:
            env["TSAN_OPTIONS"] = f"suppressions={suppressions_path}"
    return env


def run_tests(build_dir, use_tsan=False, tsan_suppressions=None):
    """Run the test suite"""
    tests_dir = build_dir / "libraries" / "pubsub_itc_fw" / "tests"
    # The second is a program of its own because it compiles the slab allocator differently (see SlabSwitchRaceTest.cpp).
    test_binaries = [tests_dir / "pubsub_itc_fw_tests", tests_dir / "pubsub_itc_fw_slab_switch_race_tests"]

    for test_binary in test_binaries:
        if not test_binary.exists():
            print(f"ERROR: Test binary not found at {test_binary}", file=sys.stderr)
            sys.exit(1)

    if use_tsan and tsan_suppressions is not None:
        print(f"NOTE: Using TSan suppressions from {Path(tsan_suppressions).resolve()}")

    for test_binary in test_binaries:
        run_command(
            test_command(test_binary, use_tsan),
            cwd=build_dir,
            description=f"Running test suite {test_binary.name}",
            env=test_environment_for(build_dir, use_tsan, tsan_suppressions)
        )

    print("\n✓ All tests passed")


def run_integration_tests(build_dir, use_tsan=False, tsan_suppressions=None):
    """Run the integration test suite. Only called after unit tests pass."""
    test_binary = (build_dir / "libraries" / "pubsub_itc_fw" /
                   "integration_tests" / "pubsub_itc_fw_integration_tests")

    if not test_binary.exists():
        print(f"NOTE: Integration test binary not found at {test_binary} — skipping")
        return

    run_command(
        test_command(test_binary, use_tsan),
        cwd=build_dir,
        description="Running integration test suite",
        env=test_environment_for(build_dir, use_tsan, tsan_suppressions)
    )

    print("\n✓ All integration tests passed")


def run_library_tests(build_dir, library, use_tsan=False, tsan_suppressions=None):
    """Run the unit tests of the named library under libraries/, whose program is named after it. Only called after the
    framework's own unit tests pass. A program that is not there is an error, because tests that are not run look the
    same as tests that pass."""
    test_binary = build_dir / "libraries" / library / f"{library}_tests"

    if not test_binary.exists():
        print(f"ERROR: the tests of {library} were not built: there is no {test_binary}", file=sys.stderr)
        sys.exit(1)

    run_command(
        test_command(test_binary, use_tsan),
        cwd=build_dir,
        description=f"Running {library} test suite",
        env=test_environment_for(build_dir, use_tsan, tsan_suppressions)
    )

    print(f"\n✓ All {library} tests passed")


def run_application_tests(build_dir, use_tsan=False, tsan_suppressions=None):
    """Run every application test binary. Only called after unit tests pass.

    The binaries are discovered rather than listed, because a list is exactly how these
    came to be unrun in the first place: five test targets were built, installed and never
    executed, since each new one had to be remembered here and none of them was. Discovery
    means a new test target in any application gates from the moment it builds.

    Finding none is treated as an error rather than a pass. A glob that has stopped matching
    looks identical to a suite in which everything succeeded, and that is the failure this
    function exists to prevent -- so it must not be able to fail that way itself.
    """
    applications_dir = build_dir / "applications"
    binaries = sorted(path for path in applications_dir.glob("*/*_tests") if path.is_file())

    if not binaries:
        print(f"ERROR: no application test binaries found under {applications_dir}.\n"
              "       The glob has stopped matching; this is a broken gate, not an empty one.",
              file=sys.stderr)
        sys.exit(1)

    for test_binary in binaries:
        run_command(
            test_command(test_binary, use_tsan),
            cwd=build_dir,
            description=f"Running {test_binary.name}",
            env=test_environment_for(build_dir, use_tsan, tsan_suppressions)
        )

    print(f"\n\u2713 All application tests passed ({len(binaries)} suites)")


def run_fix_codec_performance_tests(build_dir):
    """Run the fix_codec performance regression guard.

    Kept apart from the unit tests because it asserts on timing rather than on
    behaviour. Its main assertions are ratios -- how validation cost responds to
    field count, and how each stage compares with framing the same message -- so it
    means the same thing on a slow machine as on a fast one. The binary is absent in
    sanitizer and coverage builds, where timings measure the instrumentation.
    """
    test_binary = build_dir / "libraries" / "fix_codec" / "fix_codec_performance_tests"

    if not test_binary.exists():
        print(f"NOTE: fix_codec performance test binary not found at {test_binary} — skipping")
        return

    run_command(
        [str(test_binary)],
        cwd=build_dir,
        description="Running fix_codec performance regression tests",
        env=test_environment(build_dir)
    )

    print("\n✓ All fix_codec performance tests passed")


def install_project(build_dir, install_dir):
    """Install the project to the specified directory, if there is one."""
    if install_dir is None:
        print("NOTE: no install directory was requested; skipping installation")
        return
    run_command(
        ["cmake", "--install", str(build_dir)],
        description=f"Installing to {install_dir}",
        quiet=_is_rhel8()
    )
    print(f"\n✓ Installation complete: {install_dir}")


def clean_build(build_dir):
    """Remove build directory"""
    if build_dir.exists():
        print(f"Removing build directory: {build_dir}")
        shutil.rmtree(build_dir)
        print("✓ Build directory cleaned")
    else:
        print(f"Build directory does not exist: {build_dir}")


def check_mvn():
    """Stops the build, saying so, when Maven is not on the PATH, since the Java services cannot be built without it."""
    if shutil.which("mvn") is None:
        print("ERROR: 'mvn' not found on PATH — install Maven to build the Java admin service",
              file=sys.stderr)
        sys.exit(1)


def maven_goals(clean: bool, generate_coverage: bool):
    """Return the Maven goal list. Every build runs `package`, which runs the SpotBugs and JaCoCo checks.
    JaCoCo's HTML report is bound to the verify phase, so a coverage build runs `verify` instead.
    """
    goal = "verify" if generate_coverage else "package"
    return ["clean", goal] if clean else [goal]


def run_released_schema_checks(source_dir: Path, compatibility_checker: Path | None = None):
    """Check the Avro schemas published outside the venue against the versions already released
    (docs/pubsub/oar_external_stream.md, section 6.3).

    Without compatibility_checker, the rules the project checks itself; with it, Avro's own rules too, by that Java program.
    """
    command = [sys.executable, "python/tools/schema_checks/check_released_schemas.py"]
    description = "Checking the released Avro schemas"
    if compatibility_checker is not None:
        command += ["--compatibility-checker", str(compatibility_checker)]
        description += " by Avro's own rules"
    run_command(command, cwd=source_dir, env={**os.environ, "PYTHONPATH": str(source_dir / "python")}, description=description)


def run_event_fields_check(source_dir: Path):
    """Check that the event the order activity recorder publishes has every field of the FIX messages it is made from
    (docs/pubsub/oar_external_stream.md, section 5.3)."""
    run_command([sys.executable, "python/tools/schema_checks/check_event_has_fix_fields.py"], cwd=source_dir,
                env={**os.environ, "PYTHONPATH": str(source_dir / "python")}, description="Checking the published event against the FIX messages")


def build_avro_schema_compatibility(source_dir: Path, skip_tests: bool, clean: bool):
    """Build the Java program that applies Avro's compatibility rules, and check the schemas with it. It is not installed."""
    check_mvn()

    java_dir = source_dir / "java" / "avro-schema-compatibility"
    mvn_cmd = ["mvn"] + maven_goals(clean, False)
    if skip_tests:
        mvn_cmd.append("-DskipTests")
    run_command(mvn_cmd, cwd=java_dir, description="Building the Avro schema compatibility check")

    jars = [jar for jar in (java_dir / "target").glob("avro-schema-compatibility-*.jar") if not jar.name.startswith("original-")]
    if len(jars) != 1:
        print(f"ERROR: expected exactly one avro-schema-compatibility JAR in {java_dir / 'target'}, found: {[jar.name for jar in jars]}", file=sys.stderr)
        sys.exit(1)
    run_released_schema_checks(source_dir, compatibility_checker=jars[0])


def build_order_event_checker(source_dir: Path, install_dir: Path, skip_tests: bool, clean: bool):
    """Build the Java program that checks the order activity recorder's events, and copy it to install_dir/lib/order-event-checker.jar."""
    check_mvn()

    java_dir = source_dir / "java" / "order-event-checker"
    mvn_cmd = ["mvn"] + maven_goals(clean, False)
    if skip_tests:
        mvn_cmd.append("-DskipTests")
    run_command(mvn_cmd, cwd=java_dir, description="Building the order event checker")

    jars = [jar for jar in (java_dir / "target").glob("order-event-checker-*.jar") if not jar.name.startswith("original-")]
    if len(jars) != 1:
        print(f"ERROR: expected exactly one order-event-checker JAR in {java_dir / 'target'}, found: {[jar.name for jar in jars]}", file=sys.stderr)
        sys.exit(1)
    lib_dir = install_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(jars[0], lib_dir / "order-event-checker.jar")
    print(f"\n✓ Order event checker installed: {lib_dir / 'order-event-checker.jar'}")


def build_java_service(source_dir: Path, install_dir: Path, skip_tests: bool, clean: bool, coverage: bool = False):
    """Build the Java admin service fat JAR and copy it to install_dir/lib/."""
    check_mvn()

    java_dir = source_dir / "java" / "admin-service"
    # Coverage needs the tests to run, so it is only produced when tests are enabled.
    generate_coverage = coverage and not skip_tests
    mvn_cmd = ["mvn"] + maven_goals(clean, generate_coverage)
    if skip_tests:
        mvn_cmd.append("-DskipTests")

    run_command(mvn_cmd, cwd=java_dir, description="Building Java admin service")

    if generate_coverage:
        print(f"✓ Java coverage report (admin-service): "
              f"{java_dir / 'target' / 'site' / 'jacoco' / 'index.html'}")

    target_dir = java_dir / "target"
    candidates = [
        jar for jar in target_dir.glob("admin-service-*.jar")
        if not jar.name.startswith("original-")
    ]
    if len(candidates) != 1:
        print(f"ERROR: expected exactly one admin-service JAR in {target_dir}, "
              f"found: {[c.name for c in candidates]}", file=sys.stderr)
        sys.exit(1)

    lib_dir = install_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    jar_dst = lib_dir / "admin-service.jar"
    shutil.copy2(candidates[0], jar_dst)
    print(f"\n✓ Java admin service installed: {jar_dst}")


def build_fix_test_client(source_dir: Path, install_dir: Path, skip_tests: bool, clean: bool, coverage: bool = False):
    """Build the fix-test-client fat JAR, install it and its config into the staging tree.

    The JAR is copied to install_dir/lib/fix-test-client.jar.
    Config files (app.toml, session.cfg) are copied to
    install_dir/etc/fix_test_client/config/ so that devenv.py can start the
    service with workdir=etc/fix_test_client and session_config=config/session.cfg
    resolves correctly against the working directory.
    """
    check_mvn()

    java_dir = source_dir / "java" / "fix-test-client"
    # Coverage needs the tests to run, so it is only produced when tests are enabled.
    generate_coverage = coverage and not skip_tests
    mvn_cmd = ["mvn"] + maven_goals(clean, generate_coverage)
    if skip_tests:
        mvn_cmd.append("-DskipTests")

    run_command(mvn_cmd, cwd=java_dir, description="Building fix-test-client")

    if generate_coverage:
        print(f"✓ Java coverage report (fix-test-client): "
              f"{java_dir / 'target' / 'site' / 'jacoco' / 'index.html'}")

    target_dir = java_dir / "target"
    candidates = [
        jar for jar in target_dir.glob("fix-test-client-*.jar")
        if not jar.name.startswith("original-")
    ]
    if len(candidates) != 1:
        print(f"ERROR: expected exactly one fix-test-client JAR in {target_dir}, "
              f"found: {[c.name for c in candidates]}", file=sys.stderr)
        sys.exit(1)

    lib_dir = install_dir / "lib"
    lib_dir.mkdir(parents=True, exist_ok=True)
    jar_dst = lib_dir / "fix-test-client.jar"
    shutil.copy2(candidates[0], jar_dst)

    # Mirror java/fix-test-client/config/ → install_dir/etc/fix_test_client/config/
    # so that devenv.py can pass the absolute path to app.toml as argv[1], while
    # session_config = "config/session.cfg" in app.toml resolves against the workdir.
    config_src = java_dir / "config"
    config_dst = install_dir / "etc" / "fix_test_client" / "config"
    config_dst.mkdir(parents=True, exist_ok=True)
    for src_file in config_src.iterdir():
        if src_file.is_file():
            shutil.copy2(src_file, config_dst / src_file.name)

    print(f"\n✓ fix-test-client installed: {jar_dst}")


def add_compiler_arguments(parser):
    """Add the compiler, clang-tidy, and build-directory options to the parser."""
    add_compiler_arguments(parser)


def run_python_checks(source_dir, args):
    """Run Python lint and script help checks unless clang-tidy is applying C++ fixes."""
    if getattr(args, "clang_tidy_fix", None) is not None:
        print("NOTE: --clang-tidy-fix skips pylint and Python script --help checks.")
    elif not args.no_pylint:
        run_pylint(source_dir)
        check_scripts_support_help(source_dir)
    else:
        print("NOTE: --no-pylint is set; skipping pylint")


def test_skip_flags(args):
    """Return whether each test suite should be skipped, with the clang-tidy mode's explanation."""
    fix_mode = getattr(args, "clang_tidy_fix", None) is not None
    clang_tidy_requested = clang_tidy_enabled(args)
    skip_cpp_tests = args.no_tests or args.no_cpp_tests or (clang_tidy_requested and not fix_mode)
    skip_java_tests = args.no_tests or args.no_java_tests or clang_tidy_requested
    skip_pytest = args.no_tests or args.no_pytest or clang_tidy_requested
    if clang_tidy_requested:
        if fix_mode:
            print(
                "NOTE: --clang-tidy-fix runs C++ tests unless --no-tests or --no-cpp-tests is given. "
                "Python tests, Java, and installation remain skipped."
            )
        else:
            print(
                "NOTE: --clang-tidy will compile and link C++ targets with Clang. It will not run tests, "
                "including the Python DSL suite, build Java, or install."
            )
    if getattr(args, "clang_tidy_fix", None) is not None:
        print(f"WARNING: clang-tidy will modify source files to fix {args.clang_tidy_fix}.")
    return skip_cpp_tests, skip_java_tests, skip_pytest


def main():
    """Reads the arguments, then configures and builds the C++ and the Java and runs the tests and checks asked for, and
    returns 0 when all of it succeeded; a step that fails stops the build with its own status."""
    parser = argparse.ArgumentParser(
        description="Build script for pubsub_itc_fw_project",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  %(prog)s                                    # Build C++ and Java, run all tests
  %(prog)s --clean                            # Clean and rebuild both
  %(prog)s --no-java                          # C++ only
  %(prog)s --no-cpp                           # Java admin service only
  %(prog)s --no-tests                         # Build without running any tests
  %(prog)s --no-cpp-tests                     # Skip C++ tests only
  %(prog)s --no-java-tests                    # Skip Java tests only
  %(prog)s --no-pylint                        # Skip pylint on all project Python
  %(prog)s --skip-tla                         # Skip the install-time TLA+ check and pages
  %(prog)s --valgrind                         # C++ build with Valgrind compatibility
  %(prog)s --doxygen                          # Build and generate Doxygen docs
  %(prog)s --doxygen-only                     # Only generate documentation
  %(prog)s --doxygen --no-doxygen             # Skip Doxygen (overrides --doxygen)
        """
    )

    parser.add_argument('--clean', action='store_true',
        help='Clean build directory before building'
    )

    parser.add_argument('--valgrind', action='store_true',
        help='Build with Valgrind compatibility (disables lock-free optimizations)'
    )

    parser.add_argument('--doxygen', action='store_true',
        help='Generate Doxygen documentation after building'
    )

    parser.add_argument('--doxygen-only', action='store_true',
        help='Only generate Doxygen documentation (skip build)'
    )

    parser.add_argument('--no-doxygen', action='store_true',
        help='Skip Doxygen generation even if --doxygen or --doxygen-only is set'
    )

    parser.add_argument('--skip-tla', action='store_true',
        help='Skip the install-time TLA+ counterexample check and page generation'
    )

    parser.add_argument('--no-tests', action='store_true',
        help='Skip all tests: C++ unit+integration, the Python DSL and script tests, and Java Maven tests (pylint still runs)'
    )

    parser.add_argument('--no-cpp-tests', action='store_true',
        help='Skip C++ unit and integration tests only; Python and Java tests are unaffected'
    )

    parser.add_argument('--no-performance-tests', action='store_true',
        help='Skip the fix_codec performance regression tests only; other C++ tests are unaffected'
    )

    parser.add_argument('--no-java-tests', action='store_true',
        help='Skip Java Maven tests only (-DskipTests); C++ and Python tests are unaffected'
    )

    parser.add_argument('--no-pytest', action='store_true',
        help='Skip both Python test suites, the DSL tests and the script tests (pylint still runs; C++ and Java tests are unaffected)'
    )

    parser.add_argument('--no-pylint', action='store_true',
        help='Skip pylint, which checks all the Python under scripts/, db/ and python/, the tests included'
    )

    parser.add_argument('--no-docs-check', action='store_true',
        help='Skip the documentation checks: link resolution, and the claims the documentation makes about the code'
    )

    parser.add_argument('--jobs', '-j', type=int, metavar='N',
        help='Number of parallel build jobs (default: 4)'
    )

    parser.add_argument('--verbose', '-v', action='store_true',
        help='Show compiler and linker command lines during build'
    )

    parser.add_argument('--keep-going', '-k', action='store_true',
        help='Do not stop at the first file that fails to compile: build everything that can be built, so that '
             'one build reports every error. The build still fails at the end if anything failed'
    )

    parser.add_argument('--compiler', metavar='NAME', default=None,
        help='Build with this C compiler and its matching C++ compiler instead of the default, for example clang-14 '
             '(which uses clang++-14). The build goes to build-NAME and is staged to installed-NAME, so it never mixes '
             'with the default build. On Linux Mint 22, clang-14 needs the package libstdc++-14-dev'
    )

    clang_tidy_options = parser.add_mutually_exclusive_group()
    clang_tidy_options.add_argument('--clang-tidy', action='store_true',
        help='Run clang-tidy through CMake as C++ files compile; skip Java and installation'
    )

    clang_tidy_options.add_argument('--clang-tidy-fix', metavar='CHECK',
        help='Run clang-tidy and apply fixes for this exact check (or comma-separated check aliases)'
    )

    parser.add_argument('--build-dir', type=Path, default=None,
        help='Build directory path. Defaults to ./build for a plain build and to '
             './build-<flavour> for a build variant (build-coverage, build-asan, '
             'build-tsan, build-valgrind, build-clang-tidy-clang, plus a platform tag off the ordinary dev host) '
             'so each variant has its own build directory. '
             'An explicit value is used verbatim'
    )

    parser.add_argument('--coverage', action='store_true',
        help='Build with GCC/Clang code coverage instrumentation')

    parser.add_argument('--coverage-report', action='store_true',
        help='Generate coverage reports after running tests: LCOV + genhtml for C++, '
             'and JaCoCo HTML for the Java modules (admin-service, fix-test-client)')

    parser.add_argument('--java-coverage', action='store_true',
        help='Generate the JaCoCo HTML coverage report for the Java modules only '
             '(admin-service, fix-test-client); does not run the C++ coverage report')

    parser.add_argument('--asan', action='store_true',
        help='Build with AddressSanitizer (cannot be combined with --tsan or --valgrind)'
    )

    parser.add_argument('--tsan', action='store_true',
        help='Build with ThreadSanitizer (cannot be combined with --asan or --valgrind)'
    )

    parser.add_argument('--tsan-suppressions', type=str, metavar='FILE',
        help='Path to TSan suppressions file (only used with --tsan)'
    )

    parser.add_argument('--debug', action='store_true',
        help='Build with CMAKE_BUILD_TYPE=Debug (default: Release)'
    )

    parser.add_argument('--no-include-check', action='store_true',
        help='Do not check, as each C++ file is compiled, that it includes each header it uses and none it does not '
             '(the check runs clang-tidy with misc-include-cleaner alone, and needs clang-tidy 17 or later)'
    )

    parser.add_argument('--no-cpp', action='store_true',
        help='Skip the C++ build (cmake/make/tests/install); build Java only'
    )

    parser.add_argument('--no-java', action='store_true',
        help='Skip the Java admin service build; build C++ only'
    )

    args = parser.parse_args()

    fix_option_error = clang_tidy_fix_option_error(args)
    if fix_option_error is not None:
        parser.error(fix_option_error)

    if args.no_cpp and args.no_java:
        print("ERROR: --no-cpp and --no-java together leave nothing to build", file=sys.stderr)
        sys.exit(1)

    skip_cpp_tests, skip_java_tests, skip_pytest = test_skip_flags(args)

    # Get source directory (parent of this script)
    # The tree above scripts/, which is what every path below is relative to.
    source_dir = Path(__file__).parent.parent.resolve()
    # An explicit --build-dir wins; otherwise the flavour names it, so that forgetting the
    # flag cannot drop instrumented objects into the plain build's directory.
    build_dir = source_dir / (args.build_dir if args.build_dir is not None
                              else build_directory_name(args))
    build_directory_notice(args, build_dir)

    # Staging is separate from the build directory. Clang-tidy only analyses the C++ build and has no install directory.
    staging_dir = staging_directory(source_dir, args)
    if staging_dir is not None and staging_dir.name != "installed":
        install_directory_notice(staging_dir)

    # Sanitizer mutual exclusion checks
    if args.asan and args.tsan:
        print("ERROR: --asan and --tsan are mutually exclusive", file=sys.stderr)
        sys.exit(1)

    if args.valgrind and (args.asan or args.tsan):
        print("ERROR: --valgrind cannot be combined with --asan or --tsan", file=sys.stderr)
        sys.exit(1)

    # Handle doxygen-only mode
    if args.doxygen_only:
        if not args.no_doxygen:
            run_doxygen(source_dir, build_dir)
        else:
            print("NOTE: --no-doxygen is set; skipping Doxygen")
        return 0

    # ── C++ build ─────────────────────────────────────────────────────────────
    if not args.no_cpp:
        # Verify C++ build environment variables
        check_environment_variables()

        # Coding-standard check runs first -- violations are fatal.
        run_check_standards(source_dir)

        # A schema change that consumers could not read is found before anything is built.
        run_released_schema_checks(source_dir)
        run_event_fields_check(source_dir)

        # Python checks run before the (much slower) C++ build begins.
        run_python_checks(source_dir, args)
        if not skip_pytest:
            run_pytest(source_dir, build_dir)
            run_scripts_pytest(source_dir)
            check_tell_the_test_alone(source_dir, build_dir)

        if not args.no_docs_check:
            run_documentation_checks(source_dir)
        else:
            print("NOTE: --no-docs-check is set; skipping the documentation checks")

        if args.clean:
            clean_build(build_dir)

        build_dir.mkdir(parents=True, exist_ok=True)

        configure_cmake(build_dir, source_dir, enable_valgrind=args.valgrind,
                        enable_coverage=args.coverage, enable_asan=args.asan,
                        enable_tsan=args.tsan, install_dir=staging_dir,
                        enable_doxygen=not args.no_doxygen, enable_tla_pages=not args.skip_tla,
                        debug=args.debug,
                        compiler_options=compiler_options_for_args(args))

        build_project_for_args(build_dir, args, source_dir)

        if not skip_cpp_tests:
            run_tests(build_dir, use_tsan=args.tsan, tsan_suppressions=args.tsan_suppressions)
            for library in ("fix_codec", "scram_crypto", "external_messaging"):
                run_library_tests(build_dir, library, use_tsan=args.tsan, tsan_suppressions=args.tsan_suppressions)
            run_application_tests(build_dir, use_tsan=args.tsan, tsan_suppressions=args.tsan_suppressions)
            run_integration_tests(build_dir, use_tsan=args.tsan, tsan_suppressions=args.tsan_suppressions)
            if not args.no_performance_tests:
                run_fix_codec_performance_tests(build_dir)

        if args.coverage_report:
            generate_coverage_report(build_dir, source_dir)

        install_project(build_dir, staging_dir)

        if args.doxygen and not args.no_doxygen:
            run_doxygen(source_dir, build_dir)

    # ── Java build ────────────────────────────────────────────────────────────
    if not args.no_java and not clang_tidy_enabled(args):
        java_coverage = args.coverage_report or args.java_coverage
        build_avro_schema_compatibility(source_dir, skip_tests=skip_java_tests, clean=args.clean)
        build_order_event_checker(source_dir, staging_dir, skip_tests=skip_java_tests, clean=args.clean)
        build_java_service(source_dir, staging_dir,
                           skip_tests=skip_java_tests, clean=args.clean,
                           coverage=java_coverage)
        build_fix_test_client(source_dir, staging_dir,
                              skip_tests=skip_java_tests, clean=args.clean,
                              coverage=java_coverage)


    print("\n" + "="*60)
    print("Build process completed successfully!")
    print("="*60)

    return 0


def _report_an_unexpected_error(kind, value, trace) -> None:
    """Python's hook for an exception nothing caught: prints it, with its traceback, and says the build failed, so that
    whoever runs the build, or a script reading its output, sees BUILD FAILED whatever went wrong."""
    print(f"\n\nUnexpected error: {value}", file=sys.stderr)
    traceback.print_exception(kind, value, trace)
    print("\n" + "="*60, file=sys.stderr)
    print("BUILD FAILED", file=sys.stderr)
    print("="*60, file=sys.stderr)


if __name__ == '__main__':
    sys.excepthook = _report_an_unexpected_error
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("\n\nBuild interrupted by user", file=sys.stderr)
        print("\n" + "="*60, file=sys.stderr)
        print("BUILD FAILED", file=sys.stderr)
        print("="*60, file=sys.stderr)
        sys.exit(130)
    except SystemExit as e:
        if e.code and e.code != 0:
            print("\n" + "="*60, file=sys.stderr)
            print("BUILD FAILED", file=sys.stderr)
            print("="*60, file=sys.stderr)
        raise
