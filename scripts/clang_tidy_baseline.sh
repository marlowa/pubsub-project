#! /bin/sh
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# clang_tidy_baseline.sh -- runs clang-tidy over the project's C++ and compares the warnings with the baseline kept in
# sca-results/.
#
# clang-tidy is run by CMake as each file is compiled with Clang (scripts/build.py --clang-tidy, which builds in
# build-clang-tidy-clang/), with each file's own compiler flags and the checks CMakeLists.txt takes from
# ignore-checks.txt. The build directory is removed first (--clean), because CMake compiles only what has changed,
# and a file not compiled is not analysed; so every file is compiled again, and a run takes about 35 minutes.
#
# It writes three files in the project root:
#   clang-output.txt          clang-tidy's output: the build's log without make's own progress lines, each warning once;
#   clang-summary.txt         the number of warnings of each check (scripts/sca_summary.py);
#   clang-summary-byfile.txt  the same for each file;
# and then shows how clang-summary-byfile.txt differs from sca-results/clang-summary-byfile.txt (scripts/sca_diff.py).
#
# To make these the new baseline, copy the three files into sca-results/ and commit them.
#
# A file that does not compile with Clang stops the build, and this script with it: clang-tidy has then not analysed
# every file, so the summary would be incomplete.

cd "$(dirname "$0")/.." || exit 1

log=$(mktemp "$(pwd)/tmp/clang_tidy_build.XXXXXX") || exit 1
echo "Running the clang-tidy build; its log is $log"
if ! python3 scripts/build.py --clang-tidy --clean > "$log" 2>&1; then
    echo "Error: the clang-tidy build failed, so not every file was analysed. The errors:"
    grep -E "^[^ ]+:[0-9]+:[0-9]+: error: " "$log" | sort -u
    echo "The whole log is $log"
    exit 1
fi

# make's progress lines ("[ 40%] Building CXX object ...", "Built target ...") and its directory changes say nothing
# about the code, and are left out. clang-tidy is run once for each .cpp file, so a warning in a header is reported
# again for every file that includes it: only its first report is kept, with the lines clang-tidy prints under it.
# A file that includes a header by a relative path, such as tests/../include/pubsub_itc_fw/Reactor.hpp, has the
# header's warnings reported under that path. Each "directory/.." in a warning's path is removed first, so that the
# same warning is recognised as a repeat whichever path it was reported under, and is counted once.
grep -vE '^\[ *[0-9]+%\] |^gmake(\[[0-9]+\])?: (Entering|Leaving) directory' "$log" |
    awk '/^[^ ]+:[0-9]+:[0-9]+: (warning|error): / {
             while (sub(/\/[^\/.][^\/]*\/\.\.\//, "/")) { }
             repeat = ($0 in seen); seen[$0] = 1
         }
         !repeat { print }' > clang-output.txt
rm -f "$log"

python3 scripts/sca_summary.py --file=clang-output.txt --output=clang-summary.txt \
        --output_byfile=clang-summary-byfile.txt || { echo "Error: the summary failed."; exit 1; }
python3 scripts/sca_diff.py --previous=sca-results/clang-summary-byfile.txt --current=clang-summary-byfile.txt
