#!/usr/bin/env python3
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
"""Checks that libraries/tell_the_test can be used without the rest of this project.

The library is offered to people who want only it, so it must need nothing else here. This copies its directory
somewhere by itself, builds the copy, and runs its tests, which include the example of two servers. Something it took
from the rest of the project would be missing there, and the build or a test would fail.
"""

import argparse
import shutil
import subprocess
import sys
from pathlib import Path


def main() -> None:
    """Copies, builds and tests the library, and exits 1 if any step fails."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build-dir", type=Path, default=Path("build"), help="the build tree to work in (default: build)")
    args = parser.parse_args()
    library = Path(__file__).resolve().parent.parent / "libraries" / "tell_the_test"
    work = args.build_dir.resolve() / "tell_the_test_alone"
    shutil.rmtree(work, ignore_errors=True)
    copy, build = work / "copy", work / "build"
    shutil.copytree(library, copy, ignore=shutil.ignore_patterns("__pycache__"))
    for command in (["cmake", "-S", str(copy), "-B", str(build), f"-DPython3_EXECUTABLE={sys.executable}"],
                    ["cmake", "--build", str(build), "--parallel", "2"],
                    ["ctest", "--test-dir", str(build), "--output-on-failure", "--no-tests=error"]):
        if subprocess.run(command, check=False).returncode != 0:
            sys.exit(f"check_tell_the_test: a copy of {library} by itself failed at: {' '.join(command)}")
    print("libraries/tell_the_test builds and passes its tests by itself")


if __name__ == "__main__":
    main()
