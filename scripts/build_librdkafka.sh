#!/bin/bash
# Builds librdkafka, the Kafka client library, and its C++ wrapper librdkafka++, from an
# unpacked source release, and installs them under THIRDPARTY_DIR as
# installed/librdkafka/<version>: shared libraries, headers and CMake package files.
#
# Usage:
#   scripts/build_librdkafka.sh /path/to/librdkafka-2.15.1
#   scripts/build_librdkafka.sh --kerberos /path/to/librdkafka-2.15.1
#
# With --kerberos the library can also log in to Kafka with Kerberos, through Cyrus SASL. It goes into a
# directory of its own, installed/librdkafka/<version>-kerberos, beside the library the venue uses. The project
# is built with it by the CMake option ENABLE_KAFKA_KERBEROS. It needs the Cyrus SASL development package:
# libsasl2-dev on Mint, cyrus-sasl-devel on Rocky 8.
#
# Nothing is downloaded, so this runs on a build host with no network. The source is only read:
# the build happens in tmp/ under the directory the script is run from, not the shared /tmp, so
# the source may be mounted read-only in a container. The
# example programs are built but not installed; they stay in the build directory, which is
# printed at the end, for trying the library against a broker.
#
# Runs on Linux Mint and inside the Rocky Linux 8 container. THIRDPARTY_DIR is taken from the
# environment when set, and otherwise defaults to what scripts/devsetup.sh uses on each platform.

set -euo pipefail

usage() {
    sed -n '2,22p' "$0" | sed 's/^# \{0,1\}//'
}
if [ "$#" -eq 1 ] && { [ "$1" = "--help" ] || [ "$1" = "-h" ]; }; then
    usage
    exit 0
fi
KERBEROS=0
if [ "$#" -ge 1 ] && [ "$1" = "--kerberos" ]; then
    KERBEROS=1
    shift
fi
if [ "$#" -ne 1 ]; then
    usage >&2
    exit 1
fi

SOURCE_DIR="$(cd "$1" && pwd)"
if [ ! -f "${SOURCE_DIR}/src/rdkafka.h" ] || [ ! -f "${SOURCE_DIR}/CMakeLists.txt" ]; then
    echo "ERROR: ${SOURCE_DIR} is not a librdkafka source release (no src/rdkafka.h)" >&2
    exit 1
fi

# The version is held in rdkafka.h as one hexadecimal number, 0xMMmmrrxx: major, minor,
# revision, and a pre-release byte that is ff for a release.
VERSION_HEX="$(sed -n 's/^#define RD_KAFKA_VERSION *0x\([0-9a-fA-F]\{8\}\).*/\1/p' "${SOURCE_DIR}/src/rdkafka.h")"
if [ -z "${VERSION_HEX}" ]; then
    echo "ERROR: could not read RD_KAFKA_VERSION from ${SOURCE_DIR}/src/rdkafka.h" >&2
    exit 1
fi
RDKAFKA_VERSION="$((16#${VERSION_HEX:0:2})).$((16#${VERSION_HEX:2:2})).$((16#${VERSION_HEX:4:2}))"

. /etc/os-release
case "${ID}${VERSION_ID}" in
    linuxmint22*)
        : "${THIRDPARTY_DIR:=/home/marlowa/mystuff/thirdparty}"
        ;;
    rocky8*|rhel8*|centos8*)
        : "${THIRDPARTY_DIR:=/development/3rdparty}"
        ;;
    *)
        echo "ERROR: unrecognised platform ${ID}${VERSION_ID}; set THIRDPARTY_DIR" >&2
        : "${THIRDPARTY_DIR:?}"
        ;;
esac

BUILD_NAME="${RDKAFKA_VERSION}"
if [ "${KERBEROS}" -eq 1 ]; then
    BUILD_NAME="${RDKAFKA_VERSION}-kerberos"
fi
INSTALL_PREFIX="${THIRDPARTY_DIR}/installed/librdkafka/${BUILD_NAME}"
BUILD_DIR="${PWD}/tmp/librdkafka-${BUILD_NAME}-build"
SOURCE_COPY="${PWD}/tmp/librdkafka-${BUILD_NAME}-source"

echo "============================================================"
echo "Building librdkafka ${BUILD_NAME}"
echo "Source:         ${SOURCE_DIR}"
echo "Install prefix: ${INSTALL_PREFIX}"
echo "============================================================"

rm -rf "${BUILD_DIR}" "${SOURCE_COPY}"
mkdir -p "${PWD}/tmp"
cp -r "${SOURCE_DIR}" "${SOURCE_COPY}"
chmod -R u+w "${SOURCE_COPY}"

# librdkafka links Cyrus SASL, which brings Kerberos with it, whenever it finds its development files, and has no
# switch to refuse it. The line of its CMakeLists.txt that decides is given one, in a copy of the source.
CYRUS_LINE='  if(NOT WIN32 AND (SASL_FOUND OR WITH_SASL_CYRUS_BOOL))'
if [ "$(grep -cxF "${CYRUS_LINE}" "${SOURCE_COPY}/CMakeLists.txt")" -ne 1 ]; then
    echo "ERROR: the line of librdkafka's CMakeLists.txt that decides whether to use Cyrus SASL is not the one this script expects" >&2
    exit 1
fi
sed -i 's/^  if(NOT WIN32 AND (SASL_FOUND OR WITH_SASL_CYRUS_BOOL))$/  if(PUBSUB_KERBEROS AND (SASL_FOUND OR WITH_SASL_CYRUS_BOOL))/' \
    "${SOURCE_COPY}/CMakeLists.txt"

# librdkafka starts its threads with C11's thrd_create whenever the C library provides it, as glibc does from 2.28, and
# its CMake build has no switch to refuse. A program built with ThreadSanitizer cannot then use it. ThreadSanitizer
# learns about a new thread by intercepting pthread_create, but glibc's thrd_create calls glibc's own pthread_create
# directly, so ThreadSanitizer knows nothing of librdkafka's threads and crashes in the first of them to allocate
# memory (librdkafka issue 5418, LLVM issue 199585). So the result of librdkafka's test for C11 threads is overridden
# here, in the copy of the source, and librdkafka uses its bundled tinycthread instead, which starts threads with
# pthread_create. In glibc, C11 threads are themselves built on pthreads, so nothing else changes. The line after
# which the test's result is overridden must be found exactly once.
SETUP_LINE='include("packaging/cmake/try_compile/rdkafka_setup.cmake")'
if [ "$(grep -cxF "${SETUP_LINE}" "${SOURCE_COPY}/CMakeLists.txt")" -ne 1 ]; then
    echo "ERROR: the line of librdkafka's CMakeLists.txt that runs its test for C11 threads is not the one this script expects" >&2
    exit 1
fi
sed -i 's|^include("packaging/cmake/try_compile/rdkafka_setup.cmake")$|&\nset(WITH_C11THREADS OFF)|' "${SOURCE_COPY}/CMakeLists.txt"

# librdkafka switches most of its optional features on by itself whenever CMake happens to find
# the library each needs, so the same source built on two machines can produce two different
# libraries. Every feature is therefore set here, on or off:
#
# - Shared only: the project links its third-party libraries shared.
# - zlib on (compression), from the system package zlib-devel.
# - TLS on, from the system package openssl-devel: a production cluster will need it, and it is
#   cheaper to find out now whether it builds on RHEL8 than later.
# - SASL on, for signing in with a user name and password (SCRAM-SHA-512), which the OAR design
#   offers alongside TLS certificates. librdkafka implements SCRAM itself, on top of OpenSSL.
# - Cyrus SASL, and with it Kerberos, only with --kerberos. The check after configuring confirms it.
# - curl on, from the system package libcurl-devel. It serves signing in to the cluster with
#   OAuth, where librdkafka fetches a token from a web server.
# - zstd on (compression), from the system package libzstd-devel.
# - lz4 from the copy bundled with librdkafka rather than a system one.
# - C11 threads off, as explained above. The check after configuring confirms it.
# - Plugins off: they load code into the client at run time, which nothing here needs.
# - Tests off; the examples are built, for trying the library against a broker.
# - lib, not lib64, so the layout is the same on both platforms. librdkafka++ is given an RPATH
#   of its own directory so it finds librdkafka beside it without a library path.
cmake -S "${SOURCE_COPY}" -B "${BUILD_DIR}" \
    -DCMAKE_INSTALL_PREFIX="${INSTALL_PREFIX}" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DCMAKE_INSTALL_RPATH='$ORIGIN' \
    -DRDKAFKA_BUILD_STATIC=OFF \
    -DRDKAFKA_BUILD_TESTS=OFF \
    -DRDKAFKA_BUILD_EXAMPLES=ON \
    -DWITH_ZLIB=ON \
    -DWITH_SSL=ON \
    -DWITH_SASL=ON \
    -DPUBSUB_KERBEROS="${KERBEROS}" \
    -DWITH_CURL=ON \
    -DWITH_ZSTD=ON \
    -DENABLE_LZ4_EXT=OFF \
    -DWITH_PLUGINS=OFF

CONFIG_H="${BUILD_DIR}/generated/config.h"
if ! grep -q '^#define WITH_C11THREADS 0' "${CONFIG_H}"; then
    echo "ERROR: librdkafka was configured with C11 threads, so a program built with ThreadSanitizer cannot use it" >&2
    exit 1
fi
if ! grep -q '^#define WITH_SASL_SCRAM 1' "${CONFIG_H}"; then
    echo "ERROR: librdkafka was configured without SCRAM, so a user name and password cannot be used to sign in" >&2
    exit 1
fi
if ! grep -q "^#define WITH_SASL_CYRUS ${KERBEROS}" "${CONFIG_H}"; then
    echo "ERROR: librdkafka was configured with Cyrus SASL when it should not be, or without it when it should be." >&2
    echo "       --kerberos needs the Cyrus SASL development package (cyrus-sasl-devel, libsasl2-dev)." >&2
    exit 1
fi

# OAuth with a token fetched over the web needs both curl and TLS.
for feature in WITH_ZSTD WITH_CURL WITH_OAUTHBEARER_OIDC; do
    if ! grep -q "^#define ${feature} 1" "${CONFIG_H}"; then
        echo "ERROR: librdkafka was configured without ${feature}. Install the development packages of zstd, curl and OpenSSL" >&2
        echo "       (libzstd-devel, libcurl-devel and openssl-devel; on Mint libzstd-dev, libcurl4-openssl-dev and libssl-dev)." >&2
        exit 1
    fi
done

cmake --build "${BUILD_DIR}" --parallel "$(nproc)"
cmake --install "${BUILD_DIR}"

echo ""
echo "============================================================"
echo "librdkafka ${BUILD_NAME} installed to ${INSTALL_PREFIX}"
echo "============================================================"
echo ""
echo "Installed libraries:"
find "${INSTALL_PREFIX}" -name "librdkafka*.so*"
echo ""
echo "Built with: $(sed -n 's/^#define BUILT_WITH *"\(.*\)"/\1/p' "${BUILD_DIR}/generated/config.h" 2>/dev/null || true)"
echo "Example programs, not installed, in: ${BUILD_DIR}/examples"
