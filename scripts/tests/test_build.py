# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the build and developer-setup command options."""

from pathlib import Path
import subprocess
import sys


import devsetup
# build comes last: pylint, run from the repository root, takes it for the build/ directory there, and wants a module
# of this project after the others.
import build


SCRIPTS_DIRECTORY = Path(__file__).resolve().parent.parent


def test_build_help_lists_skip_tla():
    """build.py --help lists --skip-tla."""
    result = subprocess.run(
        [sys.executable, str(SCRIPTS_DIRECTORY / "build.py"), "--help"],
        check=True,
        capture_output=True,
        text=True,
    )

    assert "--skip-tla" in result.stdout


def test_cmake_enables_tla_pages_by_default(monkeypatch):
    """cmake is told to build the TLA+ pages unless asked not to."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(Path("build"), Path("source"))

    assert "-DENABLE_TLA_PAGES=ON" in commands[0]


def test_cmake_disables_tla_pages_when_requested(monkeypatch):
    """cmake is told not to build the TLA+ pages when asked not to."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(Path("build"), Path("source"), enable_tla_pages=False)

    assert "-DENABLE_TLA_PAGES=OFF" in commands[0]


def test_devsetup_forwards_skip_tla_to_build(monkeypatch):
    """devsetup.py passes --skip-tla on to build.py."""
    commands = []
    monkeypatch.setattr(sys, "argv", ["devsetup.py", "--skip-tla"])
    monkeypatch.setattr(devsetup, "_run", lambda command, step, cwd=None: commands.append(command))
    monkeypatch.setattr(devsetup, "_prune_old_artefacts", lambda keep: None)
    monkeypatch.setattr(devsetup, "_find_tarball", lambda: Path("release.tar.gz"))
    monkeypatch.setattr(devsetup, "_staging_dir", lambda: Path("installed"))

    devsetup.main()

    assert commands[0][-1] == "--skip-tla"


def _devsetup_steps(monkeypatch, arguments):
    """The steps devsetup.py runs with @p arguments, each as (its command, the directory it is run in), without running
    any of them."""
    steps = []
    monkeypatch.setattr(sys, "argv", ["devsetup.py", *arguments])
    monkeypatch.setattr(devsetup, "_run", lambda command, step, cwd=None: steps.append((command, cwd)))
    monkeypatch.setattr(devsetup, "_prune_old_artefacts", lambda keep: None)
    monkeypatch.setattr(devsetup, "_find_tarball", lambda: Path("release.tar.gz"))
    monkeypatch.setattr(devsetup, "_staging_dir", lambda: Path("installed"))
    devsetup.main()
    return steps


def test_devsetup_checks_the_components_that_start_on_their_own_after_the_deploy(monkeypatch):
    """After the deploy, devsetup.py runs auth_service_test.py over TLS and fix_capture_test.py against the install, from
    the project root, where each writes its temporary files."""
    steps = _devsetup_steps(monkeypatch, [])

    scripts = [Path(command[1]).name for command, _ in steps]
    assert scripts[-3:] == ["deploy.py", "auth_service_test.py", "fix_capture_test.py"]
    assert steps[-2][0][2:] == ["--tls", "--scenario", "all", "installed"]
    assert steps[-1][0][2:] == ["installed"]
    project_root = Path(devsetup.__file__).resolve().parent.parent
    assert all(cwd == project_root for _, cwd in steps[-2:])


def test_no_tests_leaves_out_the_checks_of_the_components_that_start_on_their_own(monkeypatch):
    """devsetup.py --no-tests ends with the deploy."""
    steps = _devsetup_steps(monkeypatch, ["--no-tests"])

    assert Path(steps[-1][0][1]).name == "deploy.py"


def test_a_named_compiler_has_its_own_build_and_staging_directories():
    """A build with a named compiler gets build and staging directories named after it, so it never shares the default
    build's."""
    options = build.argparse.Namespace(coverage=False, asan=False, tsan=False, valgrind=False, compiler="clang-14")

    assert build.build_directory_name(options).startswith("build-clang-14")
    assert build.install_directory_name(options).startswith("installed-clang-14")


def test_cmake_is_given_the_named_compiler_and_its_cxx_partner(monkeypatch):
    """cmake is given the named C compiler and its C++ partner, clang++-14 for clang-14."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(Path("build"), Path("source"), compiler="clang-14")

    assert "-DCMAKE_C_COMPILER=clang-14" in commands[0]
    assert "-DCMAKE_CXX_COMPILER=clang++-14" in commands[0]


def test_cmake_is_given_no_compiler_unless_one_is_named(monkeypatch):
    """cmake is given no compiler unless one is named, so that it finds the system's own."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(Path("build"), Path("source"))

    assert not any(argument.startswith("-DCMAKE_CXX_COMPILER") for argument in commands[0])


def test_keep_going_is_spelt_for_the_generator_the_build_directory_uses(tmp_path):
    """The argument that keeps a build going after a failure is the one the build directory's generator understands: -k 0
    for Ninja and -k for make."""
    (tmp_path / "CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Ninja\n", encoding="utf-8")
    assert build.keep_going_arguments(tmp_path) == ["--", "-k", "0"]

    (tmp_path / "CMakeCache.txt").write_text("CMAKE_GENERATOR:INTERNAL=Unix Makefiles\n", encoding="utf-8")
    assert build.keep_going_arguments(tmp_path) == ["--", "-k"]
