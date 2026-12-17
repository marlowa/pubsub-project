#!/bin/bash
# Wrapper script that sets environment variables and invokes devsetup.py.
# devsetup.py runs build, release, and deploy in sequence for the developer sandbox.

set -euo pipefail

# Detect platform
if [ -f /etc/os-release ]; then
    . /etc/os-release
    PLATFORM_ID="${ID}${VERSION_ID}"
else
    PLATFORM_ID="unknown"
fi

# Set versions based on platform
case "${PLATFORM_ID}" in
    linuxmint22*)
        export THIRDPARTY_DIR=/home/marlowa/mystuff/thirdparty
        # Where the write-ahead logs and the small synced files go: a disk of their own, an NVMe SSD
        # mounted lazytime, separate from the disk holding the matching engines' open-order regions.
        # Sharing a disk with a region being created held a sync for up to 5 seconds, so that an
        # instance lost the lead as it took it -- see docs/operations/filesystem_requirements.md
        # and docs/bug_list.md, BUG-0228. Set here rather than in dev.toml because
        # dev.toml serves this platform AND the Rocky/RHEL8 container, where the path does not
        # exist. Only set when the directory is really there, so that a machine without that
        # disk still builds: deploy.py then falls back to the install directory.
        if [ -d /nvme/mystuff2 ]; then
            export PUBSUB_WAL_ROOT=/nvme/mystuff2
        else
            unset PUBSUB_WAL_ROOT
        fi
        export FMT_VERSION=12.1.0
        export QUILL_VERSION=11.0.2
        export ARGPARSE_VERSION=3.2
        export GOOGLETEST_VERSION=1.17.0
        export TOMLPLUSPLUS_VERSION=3.4.0
        export ROBINMAP_VERSION=1.4.1
        export PROMETHEUS_VERSION=1.3.0
        export CPPTRACE_VERSION=1.0.4
        export RDKAFKA_VERSION=2.15.1
        # Used only by tests. Set it to nothing on the command line to build without them on a machine that lacks Avro:
        # AVRO_CPP_VERSION= scripts/devsetup.sh
        export AVRO_CPP_VERSION="${AVRO_CPP_VERSION-1.12.2}"
        export BENCHMARK_VERSION=1.9.5
        ;;
    rocky8*|rhel8*|centos8*)
        # The same path the real RHEL8 build hosts use. The Rocky 8 container mounts the
        # third-party tree there too (see README), which keeps the container validating the
        # layout production actually has. It also has to be outside the source tree: CMake
        # omits directories inside the project from the install RPATH, so a third-party tree
        # mounted under the project would link but not be found at run time.
        export THIRDPARTY_DIR=/development/3rdparty
        # No separate device here, so the logs go under the install directory. Unset rather than
        # left alone, so that a value inherited from the surrounding shell cannot send them to a
        # path that means something else on this platform.
        unset PUBSUB_WAL_ROOT
        export FMT_VERSION="11.0.2"
        export QUILL_VERSION="11.0.2"
        export ARGPARSE_VERSION="3.2"
        export GOOGLETEST_VERSION="1.10.0"
        export TOMLPLUSPLUS_VERSION=3.4.0
        export ROBINMAP_VERSION=1.4.1
        export PROMETHEUS_VERSION=1.3.0
        export CPPTRACE_VERSION=1.0.4
        export RDKAFKA_VERSION=2.15.1
        export AVRO_CPP_VERSION="${AVRO_CPP_VERSION-1.12.2}"
        export BENCHMARK_VERSION=1.9.5
        ;;
    *)
        echo "ERROR: Unrecognised platform: ${PLATFORM_ID}" >&2
        exit 1
        ;;
esac

# The unpacked Kafka and Apicurio Registry releases that the development environment runs for the order activity recorder
# (scripts/development_kafka.py and scripts/development_schema_registry.py). The deploy step starts both to set up the topics
# and the schemas. They are kept in the third-party directory on every platform, and a value already set in the shell is kept.
export PUBSUB_KAFKA_DIRECTORY="${PUBSUB_KAFKA_DIRECTORY:-${THIRDPARTY_DIR}/kafka_2.13-4.3.1}"
export PUBSUB_APICURIO_DIRECTORY="${PUBSUB_APICURIO_DIRECTORY:-${THIRDPARTY_DIR}/apicurio-registry-3.4.0}"

SCRIPT_DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" && pwd )"

# The same variables, written to tmp/cmake_env.sh for a cmake command run by hand, such as "cmake --build build" to
# rebuild one target. CMake needs them whenever it configures, and "cmake --build" configures again by itself when a
# CMake file has changed. Load the file with ". tmp/cmake_env.sh" first. It also holds the two directories of the Kafka
# and Apicurio releases, which devenv.py, deploy.py and the scripts that test the recorder need when run by hand. It is written on every run, so it always holds
# the values above, and tmp/ may be cleared at any time.
CMAKE_ENV_FILE="${SCRIPT_DIR}/../tmp/cmake_env.sh"
mkdir -p "$(dirname "${CMAKE_ENV_FILE}")"
{
    echo "# Written by scripts/devsetup.sh on every run: the variables it gives CMake. Load it with \". tmp/cmake_env.sh\""
    echo "# before a cmake command run by hand, including \"cmake --build\"."
    for name in THIRDPARTY_DIR FMT_VERSION QUILL_VERSION ARGPARSE_VERSION GOOGLETEST_VERSION TOMLPLUSPLUS_VERSION ROBINMAP_VERSION \
                PROMETHEUS_VERSION CPPTRACE_VERSION RDKAFKA_VERSION BENCHMARK_VERSION AVRO_CPP_VERSION PUBSUB_WAL_ROOT \
                PUBSUB_KAFKA_DIRECTORY PUBSUB_APICURIO_DIRECTORY; do
        if [ -n "${!name+set}" ]; then
            echo "export ${name}=$(printf '%q' "${!name}")"
        else
            echo "unset ${name}"
        fi
    done
} > "${CMAKE_ENV_FILE}"

exec python3 "${SCRIPT_DIR}/devsetup.py" "$@"
