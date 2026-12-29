# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Tests for the build and developer-setup command options."""

from pathlib import Path
import subprocess
import sys
import tempfile

import pytest

import devsetup
# build comes last: pylint, run from the repository root, takes it for the build/ directory there, and wants a module
# of this project after the others.
import build


SCRIPTS_DIRECTORY = Path(__file__).resolve().parent.parent


def _build_tree_temporary_directory():
    build_directory = SCRIPTS_DIRECTORY.parent / "build"
    build_directory.mkdir(parents=True, exist_ok=True)
    return tempfile.TemporaryDirectory(dir=build_directory)


def test_build_help_lists_skip_tla():
    """build.py --help lists --skip-tla."""
    result = subprocess.run(
        [sys.executable, str(SCRIPTS_DIRECTORY / "build.py"), "--help"],
        check=True,
        capture_output=True,
        text=True,
    )

    assert "--skip-tla" in result.stdout


def test_build_help_lists_clang_tidy():
    """build.py --help lists --clang-tidy."""
    result = subprocess.run(
        [sys.executable, str(SCRIPTS_DIRECTORY / "build.py"), "--help"],
        check=True,
        capture_output=True,
        text=True,
    )

    assert "--clang-tidy" in result.stdout
    assert "--clang-tidy-fix CHECK" in result.stdout


def test_build_project_defaults_to_four_parallel_jobs(monkeypatch):
    """A build without an explicit job count uses four parallel jobs."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append((command, kwargs)))

    build.build_project(Path("build-directory"))

    assert commands == [
        (
            ["cmake", "--build", "build-directory", "--parallel", "4"],
            {"description": "Building project (using 4 parallel jobs)"},
        )
    ]


def test_build_project_uses_explicit_job_count(monkeypatch):
    """An explicit job count overrides the default."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append((command, kwargs)))

    build.build_project(Path("build-directory"), jobs=7)

    assert commands == [
        (
            ["cmake", "--build", "build-directory", "--parallel", "7"],
            {"description": "Building project (using 7 parallel jobs)"},
        )
    ]


def test_run_command_to_log_writes_output_to_file(capsys):
    """A command's output can be captured in a file without filling the main build log."""
    with _build_tree_temporary_directory() as temporary_directory:
        log_file = Path(temporary_directory) / "doxygen-log.txt"

        build.run_command_to_log(
            [sys.executable, "-c", "print('Doxygen detail')"],
            Path.cwd(),
            "Generating Doxygen documentation",
            log_file,
        )

        assert log_file.read_text(encoding="utf-8") == "Doxygen detail\n"
        assert "\nDoxygen detail\n" not in capsys.readouterr().out


def test_run_command_to_log_reports_log_file_when_command_fails(capsys):
    """A failed command points to its full output log."""
    with _build_tree_temporary_directory() as temporary_directory:
        log_file = Path(temporary_directory) / "doxygen-log.txt"

        with pytest.raises(SystemExit, match="2"):
            build.run_command_to_log(
                [sys.executable, "-c", "import sys; print('Doxygen error'); sys.exit(2)"],
                Path.cwd(),
                "Generating Doxygen documentation",
                log_file,
            )

        assert log_file.read_text(encoding="utf-8") == "Doxygen error\n"
        assert f"Full output is in {log_file}" in capsys.readouterr().err


def test_run_doxygen_uses_the_build_directory_log(monkeypatch, capsys):
    """Doxygen writes its output to the active build directory's log."""
    with _build_tree_temporary_directory() as temporary_directory:
        temporary_path = Path(temporary_directory)
        source_dir = temporary_path / "source"
        source_dir.mkdir()
        (source_dir / "Doxyfile").write_text("PROJECT_NAME = test\n", encoding="utf-8")
        build_dir = temporary_path / "build"
        commands = []
        monkeypatch.setattr(build, "run_command_to_log", lambda *args, **kwargs: commands.append((args, kwargs)))

        build.run_doxygen(source_dir, build_dir)

        assert commands[0][0][0] == ["doxygen", "-"]
        assert commands[0][0][3] == build_dir.resolve() / "doxygen-log.txt"
        assert (f"Doxygen output is being written to {build_dir.resolve() / 'doxygen-log.txt'}"
                in capsys.readouterr().out)


@pytest.mark.parametrize(
    ("arguments", "expected_error"),
    [
        (["--clang-tidy-fix"], "expected one argument"),
        (
            ["--clang-tidy", "--clang-tidy-fix", "misc-include-cleaner"],
            "not allowed with argument --clang-tidy",
        ),
    ],
)
def test_clang_tidy_options_are_mutually_exclusive_and_fix_needs_check(arguments, expected_error):
    """The parser requires a fix check and rejects both clang-tidy modes together."""
    result = subprocess.run(
        [sys.executable, str(SCRIPTS_DIRECTORY / "build.py"), *arguments],
        check=False,
        capture_output=True,
        text=True,
    )

    assert result.returncode == 2
    assert expected_error in result.stderr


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


def test_cmake_enables_clang_tidy_when_requested(monkeypatch):
    """CMake enables its clang-tidy integration when requested."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(
        Path("build"), Path("source"),
        compiler_options=build.CMakeCompilerOptions(enable_clang_tidy=True)
    )

    assert "-DENABLE_CLANG_TIDY=ON" in commands[0]


def test_cmake_passes_clang_tidy_fix_check(monkeypatch):
    """CMake receives an explicit clang-tidy check to fix."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))
    options = build.CMakeCompilerOptions(
        enable_clang_tidy=True,
        clang_tidy_fix_check="misc-include-cleaner",
    )

    build.configure_cmake(Path("build"), Path("source"), compiler_options=options)

    assert "-DCLANG_TIDY_FIX_CHECK=misc-include-cleaner" in commands[0]


def test_cmake_passes_the_include_check_setting(monkeypatch):
    """CMake is told whether to check each file's includes, ON or OFF, so that a cached setting cannot carry over."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(Path("build"), Path("source"), compiler_options=build.CMakeCompilerOptions(enable_include_check=True))
    build.configure_cmake(Path("build"), Path("source"), compiler_options=build.CMakeCompilerOptions())

    assert "-DENABLE_INCLUDE_CHECK=ON" in commands[0]
    assert "-DENABLE_INCLUDE_CHECK=OFF" in commands[1]


def test_include_check_is_on_by_default_where_clang_tidy_can_run_it(monkeypatch):
    """With clang-tidy 17 or later, an ordinary build checks includes, and --no-include-check turns the check off."""
    monkeypatch.setattr(build, "clang_tidy_major_version", lambda: 18)

    assert build.include_check_wanted(build.argparse.Namespace(), clang_tidy_requested=False)
    assert not build.include_check_wanted(build.argparse.Namespace(no_include_check=True), clang_tidy_requested=False)


@pytest.mark.parametrize("arguments, clang_tidy_requested", [
    ({"coverage": True}, False),
    ({"asan": True}, False),
    ({"tsan": True}, False),
    ({}, True),
])
def test_include_check_is_off_for_builds_that_do_not_need_it(monkeypatch, arguments, clang_tidy_requested):
    """The coverage and sanitizer builds compile what the ordinary build checks, and a clang-tidy build runs the check
    among all its others."""
    monkeypatch.setattr(build, "clang_tidy_major_version", lambda: 18)

    assert not build.include_check_wanted(build.argparse.Namespace(**arguments), clang_tidy_requested)


@pytest.mark.parametrize("version, found", [(None, "no clang-tidy was found"), (16, "the clang-tidy found is version 16")])
def test_include_check_is_skipped_and_said_so_without_clang_tidy_17(monkeypatch, capsys, version, found):
    """Without clang-tidy 17 or later the build goes on without the check, and says why."""
    monkeypatch.setattr(build, "clang_tidy_major_version", lambda: version)

    assert not build.include_check_wanted(build.argparse.Namespace(), clang_tidy_requested=False)
    assert found in capsys.readouterr().out


def test_clang_tidy_selects_clang_as_the_compiler():
    """A clang-tidy build selects Clang unless an explicit Clang version is named."""
    options = build.compiler_options_for_args(build.argparse.Namespace(clang_tidy=True, compiler=None))
    versioned_options = build.compiler_options_for_args(
        build.argparse.Namespace(clang_tidy=True, compiler="clang-14")
    )

    assert options == build.CMakeCompilerOptions(compiler="clang", enable_clang_tidy=True)
    assert versioned_options == build.CMakeCompilerOptions(compiler="clang-14", enable_clang_tidy=True)


def test_clang_tidy_fix_selects_clang_without_the_normal_option():
    """The fix option alone enables clang-tidy and selects Clang."""
    arguments = build.argparse.Namespace(
        clang_tidy=False,
        clang_tidy_fix="misc-include-cleaner",
        compiler=None,
    )

    options = build.compiler_options_for_args(arguments)

    assert build.clang_tidy_enabled(arguments)
    assert options == build.CMakeCompilerOptions(
        compiler="clang",
        enable_clang_tidy=True,
        clang_tidy_fix_check="misc-include-cleaner",
    )


def test_cmake_uses_clang_compilers_for_clang_tidy(monkeypatch):
    """CMake receives Clang and clang++ when clang-tidy is requested."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))
    options = build.compiler_options_for_args(build.argparse.Namespace(clang_tidy=True, compiler=None))

    build.configure_cmake(Path("build"), Path("source"), compiler_options=options)

    assert "-DCMAKE_C_COMPILER=clang" in commands[0]
    assert "-DCMAKE_CXX_COMPILER=clang++" in commands[0]


def test_clang_tidy_rejects_a_non_clang_compiler():
    """A clang-tidy build cannot be explicitly configured with GCC."""
    with pytest.raises(SystemExit, match="requires a Clang compiler"):
        build.compiler_options_for_args(build.argparse.Namespace(clang_tidy=True, compiler="gcc-13"))


@pytest.mark.parametrize("check_names", ["misc-include-cleaner", "hicpp-use-auto,modernize-use-auto"])
def test_clang_tidy_fix_accepts_exact_check_names(check_names):
    """Clang-tidy fix mode accepts a check or an alias group."""
    options = build.argparse.Namespace(
        clang_tidy=False,
        clang_tidy_fix=check_names,
        no_cpp=False,
        doxygen_only=False,
    )

    assert build.clang_tidy_fix_option_error(options) is None


def test_clang_tidy_fix_rejects_patterns_and_exclusions():
    """Fix mode accepts exact check names rather than broad or exclusion patterns."""
    options = build.argparse.Namespace(
        clang_tidy=False,
        clang_tidy_fix="modernize-*",
        no_cpp=False,
        doxygen_only=False,
    )

    assert "exact clang-tidy check names" in build.clang_tidy_fix_option_error(options)


@pytest.mark.parametrize(
    ("check_names", "excluded_pattern"),
    [
        ("google-readability-namespace-comments", "google-readability-namespace-comments"),
        ("altera-example-check", "altera-*"),
        ("misc-include-cleaner,modernize-use-trailing-return-type", "modernize-use-trailing-return-type"),
    ],
)
def test_clang_tidy_fix_rejects_checks_excluded_by_ignore_file(check_names, excluded_pattern):
    """Fix mode rejects exact, wildcard, or aliased checks from the ignore file."""
    options = build.argparse.Namespace(
        clang_tidy=False,
        clang_tidy_fix=check_names,
        no_cpp=False,
        doxygen_only=False,
    )

    error = build.clang_tidy_fix_option_error(options)

    assert excluded_pattern in error


def test_cmake_disables_clang_tidy_by_default(monkeypatch):
    """CMake's clang-tidy integration is disabled for an ordinary build."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(Path("build"), Path("source"))

    assert "-DENABLE_CLANG_TIDY=OFF" in commands[0]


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
    options = build.argparse.Namespace(
        coverage=False, asan=False, tsan=False, valgrind=False, debug=False, clang_tidy=False, compiler="clang-14"
    )

    assert build.build_directory_name(options).startswith("build-clang-14")
    assert build.install_directory_name(options).startswith("installed-clang-14")


def test_clang_tidy_has_its_own_build_directory_and_no_staging_directory():
    """A clang-tidy build has its own build directory and does not have a staging directory."""
    options = build.argparse.Namespace(
        coverage=False, asan=False, tsan=False, valgrind=False, debug=False, clang_tidy=True, compiler=None
    )

    assert build.build_directory_name(options).startswith("build-clang-tidy-clang")
    assert build.install_directory_name(options) is None
    assert build.staging_directory(Path("source"), options) is None


def test_clang_tidy_fix_has_its_own_build_directory_and_no_staging_directory():
    """The standalone fix option uses the clang-tidy build directory and does not install."""
    options = build.argparse.Namespace(
        coverage=False,
        asan=False,
        tsan=False,
        valgrind=False,
        debug=False,
        clang_tidy=False,
        clang_tidy_fix="misc-include-cleaner",
        compiler=None,
    )

    assert build.build_directory_name(options).startswith("build-clang-tidy-clang")
    assert build.install_directory_name(options) is None
    assert build.staging_directory(Path("source"), options) is None


def test_clang_tidy_skips_test_suites_and_reports_why(capsys):
    """A clang-tidy build skips Python DSL, script, C++ and Java tests with a clear note."""
    options = build.argparse.Namespace(
        no_tests=False, no_cpp_tests=False, no_java_tests=False, no_pytest=False, clang_tidy=True
    )

    assert build.test_skip_flags(options) == (True, True, True)
    assert "will not run tests, including the Python DSL suite" in capsys.readouterr().out


def test_clang_tidy_fix_runs_cpp_tests_but_skips_python_and_java(capsys):
    """Fix mode runs C++ tests by default and continues to skip Python and Java."""
    options = build.argparse.Namespace(
        no_tests=False,
        no_cpp_tests=False,
        no_java_tests=False,
        no_pytest=False,
        clang_tidy=False,
        clang_tidy_fix="misc-include-cleaner",
    )

    assert build.test_skip_flags(options) == (False, True, True)
    assert "runs C++ tests unless --no-tests or --no-cpp-tests is given" in capsys.readouterr().out


@pytest.mark.parametrize("skip_option", ["no_tests", "no_cpp_tests"])
def test_clang_tidy_fix_respects_explicit_cpp_test_skip(skip_option, capsys):
    """Fix mode respects both command-line options that disable C++ tests."""
    options = build.argparse.Namespace(
        no_tests=skip_option == "no_tests",
        no_cpp_tests=skip_option == "no_cpp_tests",
        no_java_tests=False,
        no_pytest=False,
        clang_tidy=False,
        clang_tidy_fix="misc-include-cleaner",
    )

    assert build.test_skip_flags(options) == (True, True, True)
    capsys.readouterr()


def test_clang_tidy_fix_skips_python_script_checks(monkeypatch, capsys):
    """Fix mode skips pylint and checks that every Python script supports --help."""
    calls = []
    monkeypatch.setattr(build, "run_pylint", lambda _source_dir: calls.append("pylint"))
    monkeypatch.setattr(build, "check_scripts_support_help", lambda _source_dir: calls.append("script help"))
    options = build.argparse.Namespace(clang_tidy_fix="misc-include-cleaner", no_pylint=False)

    build.run_python_checks(Path("source"), options)

    assert not calls
    assert "skips pylint and Python script --help checks" in capsys.readouterr().out


def test_changed_cpp_source_files_returns_only_files_with_changed_contents():
    """Changed-file detection ignores unchanged and newly added source files."""
    changed_path = Path("/source/libraries/Changed.cpp")
    unchanged_path = Path("/source/libraries/Unchanged.hpp")
    new_path = Path("/source/libraries/New.cpp")
    original_hashes = {
        changed_path: b"before",
        unchanged_path: b"same",
    }
    current_hashes = {
        changed_path: b"after",
        unchanged_path: b"same",
        new_path: b"new",
    }

    assert build.changed_cpp_source_files(original_hashes, current_hashes) == [changed_path]


def test_clang_tidy_fix_formats_changed_cpp_files_after_a_failed_build(monkeypatch, capsys):
    """Fix mode formats only changed C++ files even when CMake reports a failure."""
    source_dir = Path("/source")
    build_dir = Path("/build")
    changed_path = source_dir / "libraries" / "Changed.cpp"
    unchanged_path = source_dir / "libraries" / "Unchanged.hpp"
    snapshots = iter(
        [
            {changed_path: b"before", unchanged_path: b"same"},
            {changed_path: b"after", unchanged_path: b"same"},
        ]
    )
    commands = []

    monkeypatch.setattr(build, "cpp_source_file_hashes", lambda *_args: next(snapshots))
    monkeypatch.setattr(build, "clang_format_executable", lambda _source_dir: "/tools/clang-format")
    monkeypatch.setattr(
        build,
        "run_command",
        lambda command, **kwargs: commands.append((command, kwargs)),
    )

    def fail_build(_build_directory, **_kwargs):
        raise SystemExit(2)

    monkeypatch.setattr(build, "build_project", fail_build)
    options = build.argparse.Namespace(
        clang_tidy=False,
        clang_tidy_fix="readability-duplicate-include",
        keep_going=False,
        jobs=4,
        verbose=False,
    )

    with pytest.raises(SystemExit, match="2"):
        build.build_project_for_args(build_dir, options, source_dir)

    assert commands == [
        (
            ["/tools/clang-format", "--style=file", "-i", str(changed_path)],
            {
                "cwd": source_dir,
                "description": "Formatting 1 C++ file changed by clang-tidy",
            },
        )
    ]
    assert "clang-tidy CMake run ended" in capsys.readouterr().err


def test_clang_tidy_enables_keep_going_and_reports_elapsed_time_on_failure(monkeypatch, capsys):
    """A failed clang-tidy build continues other targets and reports its total elapsed time."""
    build_arguments = []
    elapsed_times = iter([10.0, 12.5])
    monkeypatch.setattr(build.time, "monotonic", lambda: next(elapsed_times))

    def fail_build(_build_directory, **kwargs):
        build_arguments.append(kwargs)
        raise SystemExit(2)

    monkeypatch.setattr(build, "build_project", fail_build)
    monkeypatch.setattr(build, "cpp_source_file_hashes", lambda *_args: {})
    monkeypatch.setattr(build, "format_clang_tidy_modified_files", lambda *_args: None)
    options = build.argparse.Namespace(
        clang_tidy=False,
        clang_tidy_fix="misc-include-cleaner",
        keep_going=False,
        jobs=4,
        verbose=False,
    )

    with pytest.raises(SystemExit, match="2"):
        build.build_project_for_args(Path("build-clang-tidy-clang"), options)

    captured_output = capsys.readouterr()
    assert build_arguments[0]["keep_going"] is True
    assert "CMake keep-going is enabled" in captured_output.out
    assert "ended after 2.5 seconds with exit code 2" in captured_output.err


def test_clang_tidy_reports_elapsed_time_on_success(monkeypatch, capsys):
    """A successful clang-tidy build reports the total elapsed time once."""
    build_arguments = []
    elapsed_times = iter([10.0, 12.5])
    monkeypatch.setattr(build.time, "monotonic", lambda: next(elapsed_times))

    def complete_build(build_directory, jobs=None, verbose=False, keep_going=False):
        build_arguments.append((build_directory, jobs, verbose, keep_going))

    monkeypatch.setattr(build, "build_project", complete_build)
    options = build.argparse.Namespace(clang_tidy=True, keep_going=False, jobs=4, verbose=False)

    build.build_project_for_args(Path("build-clang-tidy-clang"), options)

    captured_output = capsys.readouterr()
    assert build_arguments[0] == (Path("build-clang-tidy-clang"), 4, False, True)
    assert captured_output.out.count("2.5 seconds") == 1
    assert "completed in 2.5 seconds" in captured_output.out


def test_install_project_skips_install_when_no_directory_is_given(monkeypatch):
    """A clang-tidy build does not run CMake's install step."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.install_project(Path("build-clang-tidy"), None)

    assert not commands


def test_cmake_is_given_the_named_compiler_and_its_cxx_partner(monkeypatch):
    """cmake is given the named C compiler and its C++ partner, clang++-14 for clang-14."""
    commands = []
    monkeypatch.setattr(build, "run_command", lambda command, **kwargs: commands.append(command))

    build.configure_cmake(
        Path("build"), Path("source"),
        compiler_options=build.CMakeCompilerOptions(compiler="clang-14")
    )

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


def test_coverage_notes_of_a_source_file_that_has_gone_are_removed_and_the_rest_kept():
    """Notes whose source is in neither tree go, with their counts; notes of a source still there, of a generated
    source, and of a source reached through .. stay."""
    with _build_tree_temporary_directory() as scratch:
        source_dir = Path(scratch) / "source"
        build_dir = Path(scratch) / "build"
        (source_dir / "library" / "src").mkdir(parents=True)
        (source_dir / "library" / "src" / "Kept.cpp").write_text("", encoding="utf-8")
        (source_dir / "shared").mkdir()
        (source_dir / "shared" / "Reached.cpp").write_text("", encoding="utf-8")
        (build_dir / "library" / "generated").mkdir(parents=True)
        (build_dir / "library" / "generated" / "Made.cpp").write_text("", encoding="utf-8")
        target = build_dir / "library" / "CMakeFiles" / "library.dir"
        (target / "src").mkdir(parents=True)
        (target / "generated").mkdir()
        (target / "__" / "shared").mkdir(parents=True)
        kept = target / "src" / "Kept.cpp.gcno"
        generated = target / "generated" / "Made.cpp.gcno"
        reached = target / "__" / "shared" / "Reached.cpp.gcno"
        gone = target / "src" / "Gone.cpp.gcno"
        gone_counts = target / "src" / "Gone.cpp.gcda"
        for file in (kept, generated, reached, gone, gone_counts):
            file.write_text("", encoding="utf-8")

        removed = build.remove_orphaned_coverage_notes(build_dir, source_dir)

        assert removed == 1
        assert not gone.exists()
        assert not gone_counts.exists()
        assert kept.exists()
        assert generated.exists()
        assert reached.exists()


def test_a_debug_build_has_its_own_build_and_staging_directories():
    """A Debug build never stages into installed/, which holds the release programs the venue is run from; a plain build does."""
    options = build.argparse.Namespace(
        coverage=False, asan=False, tsan=False, valgrind=False, debug=True, clang_tidy=False, compiler=None
    )

    assert build.build_directory_name(options).startswith("build-debug")
    assert build.install_directory_name(options).startswith("installed-debug")
    options.debug = False
    assert build.install_directory_name(options) == "installed" + build.platform_suffix()
