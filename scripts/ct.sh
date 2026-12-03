#! /bin/sh
# Copyright (c) 2024-2026 Andrew Peter Marlow. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# ct.sh -- runs clang-tidy over the project's C++ with scripts/sca.py, then summarises the warnings by check and by
# file with scripts/sca_summary.py, and compares the summary by file with the one kept in sca-results/ with
# scripts/sca_diff.py.
#
# Run from anywhere: it works in the project root, where the configuration it passes to sca.py is kept --
# includes.txt, ignore-checks.txt, extra_macros.txt and excludes.txt -- and writes clang-output.txt,
# clang-summary.txt and clang-summary-byfile.txt there.
#
# The headers the build generates, from the DSL files and the build information, are analysed as the last build left
# them, so the project must have been built first (scripts/devsetup.sh). Nothing in build/ is changed or deleted.
# excludes.txt keeps the files under build/ and thirdparty/ out of the analysis.

cd "$(dirname "$0")/.." || exit 1

for header in build/generated_dsl/fix_orders.hpp build/generated_build_info/pubsub_itc_fw/BuildInfo.hpp \
              build/libraries/pubsub_itc_fw/dsl/leader_follower.hpp; do
    if [ ! -f "$header" ]; then
        echo "Error: $header, which the build generates, is not there: build the project first (scripts/devsetup.sh)."
        exit 1
    fi
done

rm -f clang-output.txt clang-summary.txt clang-summary-byfile.txt

# sca.py's exit status is taken from the pipeline's first command, not tee's: a plain pipeline in sh reports the last.
status_file=$(mktemp "$(pwd)/tmp/ct_status.XXXXXX") || exit 1
{ python3 scripts/sca.py --includes=includes.txt --ignore_checks=ignore-checks.txt \
        --extra-macros=extra_macros.txt --exclusions=excludes.txt --batch_size=50 \
        --header_filter="$(pwd)" 2>&1; echo $? > "$status_file"; } | tee clang-output.txt
status=$(cat "$status_file")
rm -f "$status_file" compile_commands.json
if [ "$status" -ne 0 ]; then
    echo "Error: SCA failed (exit status $status)."
    exit 1
fi
python3 scripts/sca_summary.py --file=clang-output.txt --output=clang-summary.txt \
        --output_byfile=clang-summary-byfile.txt || { echo "Error: SCA summary failed."; exit 1; }
python3 scripts/sca_diff.py --previous=sca-results/clang-summary-byfile.txt --current=clang-summary-byfile.txt
