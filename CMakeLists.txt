cmake_minimum_required(VERSION 3.11 FATAL_ERROR)

if(POLICY CMP0167)
    cmake_policy(SET CMP0167 NEW)
endif()

project(pubsub_itc_fw_project
    VERSION 0.8.0
    LANGUAGES CXX
)

# ------------------------------------------------------------
# GNU standard install directories (lib vs lib64 etc.)
# ------------------------------------------------------------
include(GNUInstallDirs)

# ------------------------------------------------------------
# Global C++ settings
# ------------------------------------------------------------
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_compile_options(
    -g
    -O2
    -Wall
    -Wextra
    -pedantic
    -Wstrict-aliasing=2
    -Werror
    -Wnon-virtual-dtor
    # A name declared inside a scope that hides one outside it, such as a local that hides a member, a parameter or
    # another local, is an error: the code then reads one variable where the reader expects the other.
    -Wshadow
)

# ------------------------------------------------------------
# Valgrind / TSAN / ASAN / Coverage
# ------------------------------------------------------------
option(ENABLE_VALGRIND "Build with Valgrind compatibility" OFF)
option(ENABLE_COVERAGE "Enable code coverage instrumentation" OFF)
option(ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(ENABLE_TSAN "Build with ThreadSanitizer" OFF)
option(ENABLE_KAFKA "Build the part of the external messaging library that publishes to Kafka" ON)
option(ENABLE_KAFKA_KERBEROS "Let a program log in to Kafka with Kerberos, with the librdkafka that scripts/build_librdkafka.sh --kerberos builds" OFF)
option(ENABLE_CLANG_TIDY "Run clang-tidy on C++ files as they are built with Clang" OFF)
set(CLANG_TIDY_FIX_CHECK "" CACHE STRING "Apply clang-tidy fixes for this check only")

if(NOT ENABLE_CLANG_TIDY AND NOT CLANG_TIDY_FIX_CHECK STREQUAL "")
    message(FATAL_ERROR "CLANG_TIDY_FIX_CHECK requires ENABLE_CLANG_TIDY")
endif()

option(ENABLE_INCLUDE_CHECK "Check, as each C++ file is compiled, that it includes each header it uses and none it does not" OFF)

# misc-include-cleaner asks for the header that declares each name a file uses. For some names that is a header not
# meant to be included directly, while the header that is meant to be is already there. These are: glibc's bits/
# headers (timeval, sigset_t, pthread_t, std::chrono::ceil) behind <sys/time.h>, <signal.h>, <pthread.h> and <chrono>;
# toml++'s impl/ headers behind <toml++/toml.hpp>; fmt's base.h behind <fmt/format.h>; <sys/syslog.h>, which
# QuillLogger.cpp must not include, as the comment there explains; and the OpenSSL headers that declare its types and
# protocol version numbers behind <openssl/ssl.h> and <openssl/evp.h>. Those are openssl/types.h and openssl/prov_ssl.h
# in OpenSSL 3, and openssl/ossl_typ.h and openssl/tls1.h in OpenSSL 1.1.1, the version on Red Hat 8. The OpenSSL 3
# headers must not be named, because OpenSSL 1.1.1 does not have them. The check neither asks for nor reports as unused
# a header whose path ends with this pattern. Its option takes a list separated by semicolons, which CMake would split
# into separate arguments, so the headers are given as one pattern with alternatives. The pattern is in YAML single
# quotes, which take a backslash as it is; in double quotes \+ is an error and clang-tidy stops.
set(CLANG_TIDY_IGNORED_HEADERS [[bits/.*|toml\+\+/impl/.*|fmt/base\.h|sys/syslog\.h|openssl/types\.h|openssl/prov_ssl\.h|openssl/ossl_typ\.h|openssl/tls1\.h]])
set(CLANG_TIDY_INCLUDE_CLEANER_CONFIG "--config={CheckOptions: {misc-include-cleaner.IgnoreHeaders: '(${CLANG_TIDY_IGNORED_HEADERS})'}}")

# The full clang-tidy analysis adds two options to those above.
# readability-function-cognitive-complexity scores how hard a function is to follow by its branches and loops and how
# deeply they nest. Without IgnoreMacros it also counts the branches inside every macro the function uses, after the
# macro is expanded, such as GoogleTest's EXPECT_ and ASSERT_ macros, which have branches inside them. With it the check
# scores the code as it is written.
# misc-non-private-member-variables-in-classes reports every public data member, including those of a structure whose
# members are all public. The C++ Core Guidelines approve of such a structure (rule C.2: use a struct when the members
# can vary independently), and their own version of the check, cppcoreguidelines-non-private-member-variables-in-classes,
# leaves it alone by default. IgnoreClassesWithAllMemberVariablesBeingPublic makes the misc- version do the same, so both
# report only a class that mixes public data members with private or protected ones.
string(CONCAT CLANG_TIDY_ANALYSIS_CONFIG
    "--config={CheckOptions: {misc-include-cleaner.IgnoreHeaders: '(${CLANG_TIDY_IGNORED_HEADERS})', "
    "readability-function-cognitive-complexity.IgnoreMacros: true, "
    "misc-non-private-member-variables-in-classes.IgnoreClassesWithAllMemberVariablesBeingPublic: true}}")

if(ENABLE_CLANG_TIDY)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "ENABLE_CLANG_TIDY requires Clang as the C++ compiler")
    endif()
    find_program(CLANG_TIDY_EXECUTABLE NAMES clang-tidy)
    if(NOT CLANG_TIDY_EXECUTABLE)
        message(FATAL_ERROR "clang-tidy was requested but no clang-tidy executable was found")
    endif()
    if(NOT CLANG_TIDY_FIX_CHECK STREQUAL "")
        if(NOT CLANG_TIDY_FIX_CHECK MATCHES "^[A-Za-z0-9_.-]+(,[A-Za-z0-9_.-]+)*$")
            message(FATAL_ERROR "CLANG_TIDY_FIX_CHECK must contain exact clang-tidy check names separated by commas")
        endif()
        set(CLANG_TIDY_CHECKS "-*;${CLANG_TIDY_FIX_CHECK}")
        message(STATUS "Applying clang-tidy fixes for checks: ${CLANG_TIDY_FIX_CHECK}")
    else()
        file(STRINGS "${CMAKE_SOURCE_DIR}/ignore-checks.txt" CLANG_TIDY_IGNORED_CHECKS)
        set(CLANG_TIDY_CHECKS "*")
        foreach(check IN LISTS CLANG_TIDY_IGNORED_CHECKS)
            string(STRIP "${check}" check)
            if(NOT check STREQUAL "" AND NOT check MATCHES "^#")
                string(REGEX REPLACE "^-+" "" check "${check}")
                list(APPEND CLANG_TIDY_CHECKS "-${check}")
            endif()
        endforeach()
        message(STATUS "Running clang-tidy with checks from ignore-checks.txt: ${CLANG_TIDY_EXECUTABLE}")
    endif()
    string(REPLACE ";" "," CLANG_TIDY_CHECK_ARGUMENT "${CLANG_TIDY_CHECKS}")
    set(CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_EXECUTABLE};--checks=${CLANG_TIDY_CHECK_ARGUMENT}")
    list(APPEND CMAKE_CXX_CLANG_TIDY "${CLANG_TIDY_ANALYSIS_CONFIG}")
    # CLANG_TIDY is defined for clang-tidy alone, not for the compile, so the program built is the same. It turns each
    # logging macro into one function call that takes every argument; LoggingMacros.hpp explains why. The include check
    # below does not define it, so it sees the headers the real macros use.
    list(APPEND CMAKE_CXX_CLANG_TIDY "--extra-arg=-DCLANG_TIDY")
    if(NOT CLANG_TIDY_FIX_CHECK STREQUAL "")
        # Fixes are applied to the file being compiled only. Files are compiled several at a time, and two that
        # include the same header would both write their fixes into it.
        list(APPEND CMAKE_CXX_CLANG_TIDY "--fix")
    else()
        # Without a header filter clang-tidy reports only on the .cpp file it is given. The filter makes it report on
        # the project's own headers as well: those under applications/ and libraries/, and not the headers the build
        # generates, which are in the build directory, nor those of other libraries, which are outside the project.
        # A header's warnings are then reported once for each file that includes it; scripts/clang_tidy_baseline.sh
        # keeps one copy of each.
        string(REGEX REPLACE "([][+.*()^$?|\\\\])" "\\\\\\1" CLANG_TIDY_SOURCE_DIR_PATTERN "${CMAKE_SOURCE_DIR}")
        list(APPEND CMAKE_CXX_CLANG_TIDY "--header-filter=^${CLANG_TIDY_SOURCE_DIR_PATTERN}/(applications|libraries)/")
    endif()
elseif(ENABLE_INCLUDE_CHECK)
    # The include check runs clang-tidy on each C++ file just before it is compiled, so an incremental build checks only
    # the files it compiles again: those changed, and those including a header that changed. A file that includes a
    # header it does not use, or uses a name without including the header that declares it, fails to build
    # (misc-include-cleaner). So does a file that uses the value of a std::optional without first making sure it holds
    # one (bugprone-unchecked-optional-access), or declares an enum with a larger base type than its values need
    # (performance-enum-size): the project has none of either, and these two checks keep it so. The header filter makes
    # clang-tidy report those two in the project's own headers as well; misc-include-cleaner looks only at the file
    # being compiled, whatever the filter. It works with GCC as well as Clang: clang-tidy parses the file with the flags GCC is given.
    # -Wno-everything turns off Clang's own compiler warnings while it does, which the check does not need and which
    # -Werror would turn into errors where Clang warns and GCC does not.
    find_program(CLANG_TIDY_EXECUTABLE NAMES clang-tidy)
    if(NOT CLANG_TIDY_EXECUTABLE)
        message(FATAL_ERROR "ENABLE_INCLUDE_CHECK needs clang-tidy, and none was found")
    endif()
    execute_process(COMMAND "${CLANG_TIDY_EXECUTABLE}" --version OUTPUT_VARIABLE CLANG_TIDY_VERSION_TEXT)
    string(REGEX MATCH "version ([0-9]+)" CLANG_TIDY_VERSION_MATCH "${CLANG_TIDY_VERSION_TEXT}")
    if(NOT CMAKE_MATCH_1 OR CMAKE_MATCH_1 LESS 17)
        message(FATAL_ERROR "ENABLE_INCLUDE_CHECK needs clang-tidy 17 or later, the first with misc-include-cleaner; "
                            "${CLANG_TIDY_EXECUTABLE} is: ${CLANG_TIDY_VERSION_TEXT}")
    endif()
    set(CLANG_TIDY_EVERY_BUILD_CHECKS "misc-include-cleaner,bugprone-unchecked-optional-access,performance-enum-size")
    string(REGEX REPLACE "([][+.*()^$?|\\\\])" "\\\\\\1" CLANG_TIDY_SOURCE_DIR_PATTERN "${CMAKE_SOURCE_DIR}")
    set(CMAKE_CXX_CLANG_TIDY
        "${CLANG_TIDY_EXECUTABLE};--checks=-*,${CLANG_TIDY_EVERY_BUILD_CHECKS};--warnings-as-errors=${CLANG_TIDY_EVERY_BUILD_CHECKS};--quiet"
        "--extra-arg=-Wno-everything;${CLANG_TIDY_INCLUDE_CLEANER_CONFIG}"
        "--header-filter=^${CLANG_TIDY_SOURCE_DIR_PATTERN}/(applications|libraries)/")
    message(STATUS "Checking the includes of each C++ file as it is compiled: ${CLANG_TIDY_EXECUTABLE}")
else()
    set(CMAKE_CXX_CLANG_TIDY "")
endif()

if(ENABLE_VALGRIND)
    message(STATUS "Valgrind mode enabled")
    # USING_VALGRIND: an instrumented build, slow, in which FixedSizeMemoryPool takes its mutex path because
    # the instrumentation cannot model its 16-byte compare-and-exchange. Defined for ThreadSanitizer too.
    # VALGRIND_BUILD: Valgrind only. LockFreeMessageQueue takes its mutex variant and application threads do
    # not poll before blocking, because Valgrind runs one thread at a time and cannot model the lock-free queue.
    # ThreadSanitizer can, so it checks the real queue and the polling.
    add_compile_definitions(USING_VALGRIND VALGRIND_BUILD)
else()
    message(STATUS "Valgrind mode disabled")
    if(NOT ENABLE_TSAN)
        if(CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL "11.0")
            add_compile_options(-mcx16 -march=x86-64-v2)
        else()
            add_compile_options(-mcx16 -msse4.2 -mpopcnt)
        endif()
    endif()
endif()

if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_options(-g -O0)
else()
    # -fno-omit-frame-pointer preserves frame pointers for perf/flamegraph
    # profiling without measurable impact on throughput at O2.
    add_compile_options(-g -O2 -fno-omit-frame-pointer)
endif()

if(ENABLE_COVERAGE)
    message(STATUS "Building with code coverage instrumentation")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        add_compile_options(-O0 -g --coverage -fprofile-arcs -ftest-coverage -fno-inline -fno-inline-functions -fprofile-update=atomic)
        add_link_options(--coverage)
    else()
        message(FATAL_ERROR "Coverage enabled, but compiler does not support GCC/Clang coverage flags")
    endif()
else()
    add_definitions(-DENABLE_PERFORMANCE_TESTS)
endif()

if(ENABLE_ASAN)
    message(STATUS "AddressSanitizer enabled")
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
    # GCC's warning that a value "may be used uninitialized" is not reliable in this build: the checking code
    # AddressSanitizer adds around each memory access confuses the analysis behind the warning, and GCC 13 reports
    # members of a std::optional as read uninitialized on paths that never read them, in one file after another. GCC's
    # manual says the sanitizers can cause such false warnings. The warning stays on, as an error, in every other build,
    # which compiles the same code, and AddressSanitizer itself reports a real read of memory that was never written.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
        add_compile_options(-Wno-maybe-uninitialized)
    endif()
endif()

# Thread-confinement checking for the framework's thread-confined containers. Debug, ASan and
# coverage builds only: the check is a thread-local read on every operation, and a release hot
# path should not pay it to verify what the threading design already guarantees. Coverage is
# included so that the check's own failure path is exercised and measured.
if(CMAKE_BUILD_TYPE STREQUAL "Debug" OR ENABLE_ASAN OR ENABLE_COVERAGE)
    message(STATUS "Thread-confinement checks enabled")
    add_compile_definitions(PUBSUB_ITC_FW_THREAD_CHECKS)
endif()

if(ENABLE_TSAN)
    message(STATUS "ThreadSanitizer enabled")
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
    add_compile_definitions(USING_VALGRIND)
endif()

# ------------------------------------------------------------
# Python3
# ------------------------------------------------------------
find_package(Python3 REQUIRED COMPONENTS Interpreter)
message(STATUS "Python3: ${Python3_EXECUTABLE}")
# The code generators in python/tools/code_generators import the dsl, dd_to_dsl and fix_dictionary packages, which are
# in the python directory. Every generator is run with that directory on PYTHONPATH, so the scripts import them in the
# ordinary way and need not find the directory themselves.
set(GENERATOR_PYTHON ${CMAKE_COMMAND} -E env "PYTHONPATH=${CMAKE_SOURCE_DIR}/python" ${Python3_EXECUTABLE})

# ------------------------------------------------------------
# C++ coding-standards gate
# ------------------------------------------------------------
# Runs on EVERY build regardless of entry point -- build.sh/build.py, a bare
# `cmake --build`, or an IDE. check_standards.py scans the C++ sources (line
# length, naming, nullptr, etc.) and returns non-zero on any violation, which
# fails the build. build.py also runs it as a fast pre-flight, but wiring it
# into CMake here is what guarantees an IDE or direct cmake build cannot bypass
# the checks -- which is how over-length lines had slipped into the tree.
add_custom_target(check_standards ALL
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/scripts/check_standards.py"
    WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    COMMENT "Checking C++ coding standards (check_standards.py)"
    VERBATIM
)

# ------------------------------------------------------------
# Third-party discovery
# ------------------------------------------------------------
if(NOT DEFINED ENV{THIRDPARTY_DIR})
    message(FATAL_ERROR "THIRDPARTY_DIR environment variable is not set.")
endif()

set(THIRDPARTY_DIR $ENV{THIRDPARTY_DIR})
set(FMT_VERSION $ENV{FMT_VERSION})
set(QUILL_VERSION $ENV{QUILL_VERSION})
set(ARGPARSE_VERSION_FROM_ENV $ENV{ARGPARSE_VERSION})
set(GOOGLETEST_VERSION $ENV{GOOGLETEST_VERSION})
set(TOMLPLUSPLUS_VERSION $ENV{TOMLPLUSPLUS_VERSION})
set(ROBINMAP_VERSION $ENV{ROBINMAP_VERSION})
set(PROMETHEUS_VERSION $ENV{PROMETHEUS_VERSION})
set(CPPTRACE_VERSION $ENV{CPPTRACE_VERSION})
set(RDKAFKA_VERSION $ENV{RDKAFKA_VERSION})
# Optional: only libraries/pubsub_itc_fw/benchmarks uses Google Benchmark, and it builds nothing
# without it.
set(BENCHMARK_VERSION $ENV{BENCHMARK_VERSION})
# Only tests use the Avro C++ library, to check what the venue's own Avro encoder writes. The venue does not use it. A
# machine without it can build everything else by setting AVRO_CPP_VERSION to nothing.
set(AVRO_CPP_VERSION $ENV{AVRO_CPP_VERSION})

list(PREPEND CMAKE_PREFIX_PATH ${THIRDPARTY_DIR})
list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake_modules")

list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/fmt/${FMT_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/quill/${QUILL_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/argparse/${ARGPARSE_VERSION_FROM_ENV}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/googletest/${GOOGLETEST_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/tomlplusplus/${TOMLPLUSPLUS_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/tsl-robin-map/${ROBINMAP_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/prometheus-cpp/${PROMETHEUS_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/cpptrace/${CPPTRACE_VERSION}")
set(RDKAFKA_PREFIX "${THIRDPARTY_DIR}/installed/librdkafka/${RDKAFKA_VERSION}")
if(ENABLE_KAFKA_KERBEROS)
    string(APPEND RDKAFKA_PREFIX "-kerberos")
endif()
list(APPEND CMAKE_PREFIX_PATH "${RDKAFKA_PREFIX}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/benchmark/${BENCHMARK_VERSION}")
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/installed/avro-cpp/${AVRO_CPP_VERSION}")
# Second candidate prefix for the same package. An RHEL8 target's third-party tree holds it
# directly under THIRDPARTY_DIR and names the directory after the metric system rather than
# after the C++ client, so the prefix above does not exist there and 0.3.0 would not configure.
# Offering both costs a directory that is not searched; requiring one costs a platform.
list(APPEND CMAKE_PREFIX_PATH "${THIRDPARTY_DIR}/prometheus/${PROMETHEUS_VERSION}")

# Each package prefix is on CMAKE_PREFIX_PATH above, and that is the whole mechanism.
# find_package(... REQUIRED CONFIG) already searches lib64, lib and share beneath a prefix and
# accepts either the <name>Config.cmake or the <name>-config.cmake spelling, so a third-party
# tree that is missing, is the wrong version, or was built for a different platform fails here
# at configure time, with CMake's own report of every path it tried for the named package.
# A package installed somewhere else again needs no change here: cmake reads <name>_DIR from the
# environment, so prometheus-cpp_DIR=/some/path/lib64/cmake/prometheus-cpp is enough.
find_package(fmt REQUIRED CONFIG)
find_package(quill REQUIRED CONFIG)
find_package(argparse REQUIRED CONFIG)
find_package(GTest REQUIRED CONFIG)
find_package(tsl-robin-map REQUIRED CONFIG)
# Brings in prometheus-cpp::core and ::pull (and ::push, unused). Its package config
# find_dependency()s Threads, ZLIB (the build has compression on) and CURL (push enabled),
# so those must be present on the host even though only the pull path is wanted here.
find_package(prometheus-cpp REQUIRED CONFIG)
# Stack traces captured where an exception is thrown rather than where it is caught. Its package
# config find_dependency()s libdwarf, which cpptrace builds itself and installs into the same
# prefix, so the prefix above satisfies both and there is nothing else to find. libdwarf is a
# static archive inside libcpptrace.so; only the one shared library is deployed.
find_package(cpptrace REQUIRED CONFIG)
# librdkafka, the Kafka client library, built by scripts/build_librdkafka.sh. The exact version is asked for because the version
# is chosen by testing it with scripts/kafka_client_test.py, and another one found elsewhere on the machine has not been tested.
if("${RDKAFKA_VERSION}" STREQUAL "")
    message(FATAL_ERROR "The environment variable RDKAFKA_VERSION is not set. It names the version of librdkafka to build with, and "
                        "scripts/devsetup.sh and scripts/build.sh set it")
endif()
find_package(RdKafka "${RDKAFKA_VERSION}" EXACT REQUIRED CONFIG)
if(ENABLE_KAFKA_KERBEROS AND NOT RdKafka_DIR MATCHES "-kerberos/")
    message(FATAL_ERROR "ENABLE_KAFKA_KERBEROS is on, and the librdkafka found is ${RdKafka_DIR}. Build the one with Kerberos with "
                        "scripts/build_librdkafka.sh --kerberos, and use a build directory of its own")
endif()
find_package(OpenSSL REQUIRED)
# libcurl, with which a program that publishes to Kafka asks the schema registry about its schemas as it starts. It is the operating
# system's own package, libcurl4-openssl-dev on Mint and libcurl-devel on RHEL8, and is never built by this project.
if(ENABLE_KAFKA)
    find_package(CURL REQUIRED)
endif()
if("${AVRO_CPP_VERSION}" STREQUAL "")
    message(WARNING "AVRO_CPP_VERSION is not set, so the tests that check the venue's Avro encoder against Avro's own library are not built")
else()
    find_package(avro-cpp CONFIG)
    if(NOT avro-cpp_FOUND)
        message(FATAL_ERROR "Avro C++ ${AVRO_CPP_VERSION} was not found in ${THIRDPARTY_DIR}/installed/avro-cpp. Build it with "
                            "scripts/build_avro_cpp.sh, or set the environment variable AVRO_CPP_VERSION to nothing to build without "
                            "the tests that use it")
    endif()
endif()

find_package(PkgConfig)
if(PkgConfig_FOUND)
    pkg_check_modules(NUMA numa)
endif()

# ------------------------------------------------------------
# Finding third-party shared libraries at run time
# ------------------------------------------------------------
# Third-party shared libraries stay where they were built, under THIRDPARTY_DIR, and are never
# copied next to our own binaries. Installed targets therefore need the path recorded in them:
# USE_LINK_PATH puts the directory of every linked library that lives outside the build tree
# into the installed target's run-time search path, so the set follows whatever was actually
# linked rather than a list maintained by hand.
set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

# Emit DT_RPATH, not the DT_RUNPATH that current binutils default to. The two differ in
# precedence: DT_RUNPATH is consulted after LD_LIBRARY_PATH, DT_RPATH before it. A deployment
# host with a populated central library directory on LD_LIBRARY_PATH would otherwise supply its
# copy of a third-party library in preference to the one this build linked against, and a
# mismatch there surfaces as a missing symbol at start-up rather than anything nameable.
# add_link_options would be tidier but needs CMake 3.13; the declared minimum here is 3.11.
string(APPEND CMAKE_EXE_LINKER_FLAGS " -Wl,--disable-new-dtags")
string(APPEND CMAKE_SHARED_LINKER_FLAGS " -Wl,--disable-new-dtags")

# ------------------------------------------------------------
# Doxygen target (runs at install time)
# ------------------------------------------------------------
option(ENABLE_DOXYGEN "Generate Doxygen documentation at install time" ON)

# On the RHEL8 family, graphviz/dot makes Doxygen extremely slow. Auto-detect that
# family so we can run Doxygen WITHOUT dot there (built-in class inheritance
# diagrams only), while Mint and other hosts keep the full dot graphs. Overridable
# via -DDOXYGEN_DISABLE_DOT=ON/OFF.
set(_pubsub_el8_family OFF)
if(EXISTS "/etc/os-release")
    file(READ "/etc/os-release" _pubsub_os_release)
    if(_pubsub_os_release MATCHES "(rhel|rocky|centos|almalinux)" AND
       _pubsub_os_release MATCHES "VERSION_ID=\"?8")
        set(_pubsub_el8_family ON)
    endif()
endif()
option(DOXYGEN_DISABLE_DOT
       "Run Doxygen without graphviz dot (much faster on RHEL8; disables dot graphs and the \\dotfile architecture map, keeps built-in class diagrams)"
       ${_pubsub_el8_family})

find_package(Doxygen QUIET)
if(DOXYGEN_FOUND AND ENABLE_DOXYGEN)
    set(DOXYGEN_OUTPUT_DIR "${CMAKE_BINARY_DIR}/docs")

    # The committed Doxyfile hardcodes a RELATIVE "OUTPUT_DIRECTORY = build/docs", and this
    # target runs doxygen with WORKING_DIRECTORY = the source tree. Handed that file
    # directly, doxygen therefore writes to <source>/build/docs no matter what
    # CMAKE_BINARY_DIR is -- so a build configured elsewhere silently wrote its docs over
    # the default build tree's. That is how the Rocky container, which bind-mounts this
    # repo and runs as root, left 3488 root-owned files in the host's build/docs and broke
    # every subsequent host build with a permission error nowhere near the real cause.
    #
    # So the Doxyfile is never passed to doxygen as-is. A small generated wrapper @INCLUDEs
    # it and overrides OUTPUT_DIRECTORY with an absolute path; doxygen applies config lines
    # top to bottom and the last assignment of a key wins. The committed file stays valid
    # for a plain `doxygen Doxyfile` run by hand, which is why it is not simply edited.
    # build.py's run_doxygen() does the same thing by piping the config in on stdin.
    set(_pubsub_doxyfile "${CMAKE_BINARY_DIR}/Doxyfile.generated")
    set(_pubsub_doxyfile_overrides
        "# Generated by CMake -- do not edit. Overrides of the committed Doxyfile.\n"
        "@INCLUDE = ${CMAKE_SOURCE_DIR}/Doxyfile\n"
        "OUTPUT_DIRECTORY = ${DOXYGEN_OUTPUT_DIR}\n"
    )

    if(DOXYGEN_DISABLE_DOT)
        # HAVE_DOT=NO is all that is needed: Doxygen then draws class inheritance
        # diagrams with its built-in generator (the CLASS_DIAGRAMS default is YES),
        # and every dot-only graph is skipped. We deliberately do NOT set
        # CLASS_DIAGRAMS explicitly -- it is obsolete on doxygen 1.9+, and with
        # WARN_AS_ERROR=FAIL_ON_WARNINGS that would fail the build on newer hosts.
        # The extra GRAPH=NO lines are belt-and-braces (they are auto-off anyway).
        list(APPEND _pubsub_doxyfile_overrides
            "HAVE_DOT            = NO\n"
            "COLLABORATION_GRAPH = NO\n"
            "INCLUDE_GRAPH       = NO\n"
            "INCLUDED_BY_GRAPH   = NO\n"
            "GRAPHICAL_HIERARCHY = NO\n"
            "DIRECTORY_GRAPH     = NO\n"
        )
        # The architecture map is a \dotfile graph, so it is not rendered without
        # dot; its post-build link check only makes sense when dot is enabled.
        set(_pubsub_archmap_check
            COMMAND ${CMAKE_COMMAND} -E echo
                    "Skipping architecture-map check (dot disabled -- no map rendered)")
        message(STATUS "Doxygen: dot disabled (RHEL8-style fast docs); built-in class diagrams only")
    else()
        # Fail the build if any architecture-map box points at a bare directory.
        # doxygen 1.8.14 (RHEL8) does not fail on an unresolved \ref inside a dot
        # URL, so this catches dead map links that WARN_AS_ERROR would miss there.
        set(_pubsub_archmap_check
            COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_SOURCE_DIR}/scripts/check_architecture_map.py"
                    "${DOXYGEN_OUTPUT_DIR}/html")
    endif()

    # Doxygen 1.8.14, the newest packaged for RHEL8, emits 893 warnings on documents that 1.9.8
    # builds with none -- 393 of them "found subsection command outside of section context", which
    # is its older reading of markdown headings rather than anything wrong with the documents. With
    # WARN_AS_ERROR = YES it stops at the first, so the RHEL8 documentation build produces nothing
    # at all unless somebody remembers to pass WARN_AS_ERROR=NO by hand.
    #
    # The documentation has to BUILD on RHEL8 -- it is demonstrated from there -- and the warnings
    # are noise rather than failure, so the gate is turned off where it cannot pass and left on
    # where it can. The gate still does its job: documents are authored on the development host,
    # where 1.9.8 reports zero warnings and any new fault fails the build.
    #
    # Version-conditional rather than a second Doxyfile, which is the same shape as
    # DOXYGEN_DISABLE_DOT above: one committed configuration, overridden per platform.
    # See docs/bug_list.md, BUG-0050.
    if(DOXYGEN_VERSION VERSION_LESS 1.9)
        list(APPEND _pubsub_doxyfile_overrides "WARN_AS_ERROR = NO\n")
        message(STATUS "Doxygen ${DOXYGEN_VERSION}: warnings-as-errors disabled -- it predates the "
                       "markdown handling these documents use. The gate runs on 1.9+ hosts.")
    endif()

    string(JOIN "" _pubsub_doxyfile_content ${_pubsub_doxyfile_overrides})
    file(WRITE "${_pubsub_doxyfile}" "${_pubsub_doxyfile_content}")

    add_custom_target(doxygen_docs
        COMMAND ${CMAKE_COMMAND} -E make_directory "${DOXYGEN_OUTPUT_DIR}"
        COMMAND ${DOXYGEN_EXECUTABLE} "${_pubsub_doxyfile}"
        ${_pubsub_archmap_check}
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Generating API documentation with Doxygen"
        VERBATIM
    )

    set(_pubsub_doxygen_log "${CMAKE_BINARY_DIR}/doxygen-log.txt")
    install(CODE "
        message(STATUS \"Running Doxygen (full output in ${_pubsub_doxygen_log})...\")
        execute_process(
            COMMAND \"${CMAKE_COMMAND}\" --build \"${CMAKE_BINARY_DIR}\" --target doxygen_docs
            RESULT_VARIABLE _doxy_result
            OUTPUT_FILE \"${_pubsub_doxygen_log}\"
            ERROR_FILE \"${_pubsub_doxygen_log}\"
        )
        if(NOT _doxy_result EQUAL 0)
            # Fatal, not a warning. A warning here is how a documentation build stayed
            # broken unnoticed: it scrolls past in the middle of the install output.
            message(FATAL_ERROR \"Doxygen failed with exit code \${_doxy_result}; full output is in ${_pubsub_doxygen_log}\")
        endif()
    ")

    install(DIRECTORY "${DOXYGEN_OUTPUT_DIR}/html/"
        DESTINATION "${CMAKE_INSTALL_DOCDIR}"
        OPTIONAL
    )
elseif(NOT DOXYGEN_FOUND)
    message(STATUS "Doxygen not found -- documentation will not be generated")
else()
    message(STATUS "Doxygen disabled (ENABLE_DOXYGEN=OFF)")
endif()

# ------------------------------------------------------------
# TLA+ counterexample pages (run at install time)
#
# scripts/tla_trace_pages.py reruns each counterexample recorded for the leadership design
# (docs/availability/tla/MajorityLeaseHA.tla and FollowerBehindHA.tla) with the TLC model checker. It fails if any
# of them no longer breaks the property it is listed against, or if a committed safety trace in
# docs/availability/tla/traces/ no longer matches what TLC produces. It writes the traces and a
# web page that steps through them into ${CMAKE_BINARY_DIR}/tla_pages, which is installed beside
# the Doxygen output. The whole run takes a few seconds.
#
# scripts/check_tla_models.py then runs the committed configurations that finish within minutes, in docs/framework/tla/ and
# docs/availability/tla/, and fails if any gives a result other than the one the findings record. It keeps a record of what
# has passed in ${CMAKE_BINARY_DIR}/tla_models, and repeats a configuration only when something its result depends on has changed.
# The first run takes a few minutes, and a later one with nothing changed under a second.
#
# TLC needs Java and tla2tools.jar, release 1.8.0 from https://github.com/tlaplus/tlaplus/releases.
# The jar is taken from -DTLA2TOOLS_JAR, then the TLA2TOOLS_JAR environment variable, then
# $THIRDPARTY_DIR/tla2tools-1.8.0/tla2tools.jar. Without Java or the jar the step is skipped with
# a message, in the same way as Doxygen when it is not installed.
# ------------------------------------------------------------
option(ENABLE_TLA_PAGES "Reproduce the TLA+ counterexamples and write their web page at install time" ON)
set(TLA2TOOLS_JAR "" CACHE FILEPATH "Path to tla2tools.jar, release 1.8.0")

set(_pubsub_tla_jar "${TLA2TOOLS_JAR}")
if(NOT _pubsub_tla_jar AND DEFINED ENV{TLA2TOOLS_JAR})
    set(_pubsub_tla_jar "$ENV{TLA2TOOLS_JAR}")
endif()
if(NOT _pubsub_tla_jar AND DEFINED ENV{THIRDPARTY_DIR})
    set(_pubsub_tla_jar "$ENV{THIRDPARTY_DIR}/tla2tools-1.8.0/tla2tools.jar")
endif()

find_package(Java COMPONENTS Runtime QUIET)
if(ENABLE_TLA_PAGES AND Java_JAVA_EXECUTABLE AND _pubsub_tla_jar AND EXISTS "${_pubsub_tla_jar}")
    set(_pubsub_tla_output_dir "${CMAKE_BINARY_DIR}/tla_pages")
    add_custom_target(tla_trace_pages
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/scripts/tla_trace_pages.py"
                --output-dir "${_pubsub_tla_output_dir}"
                --jar "${_pubsub_tla_jar}"
                --java "${Java_JAVA_EXECUTABLE}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Reproducing the TLA+ counterexamples with TLC"
        VERBATIM
    )
    add_custom_target(check_tla_models
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/scripts/check_tla_models.py"
                --output-dir "${CMAKE_BINARY_DIR}/tla_models"
                --jar "${_pubsub_tla_jar}"
                --java "${Java_JAVA_EXECUTABLE}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        COMMENT "Checking the TLA+ models with TLC"
        VERBATIM
    )

    install(CODE "
        message(STATUS \"Reproducing the TLA+ counterexamples...\")
        execute_process(
            COMMAND \"${CMAKE_COMMAND}\" --build \"${CMAKE_BINARY_DIR}\" --target tla_trace_pages
            RESULT_VARIABLE _tla_result
        )
        if(NOT _tla_result EQUAL 0)
            # Fatal for the same reason as Doxygen: a warning scrolls past unnoticed.
            message(FATAL_ERROR \"The TLA+ counterexample check failed with exit code \${_tla_result}\")
        endif()
        message(STATUS \"Checking the TLA+ models...\")
        execute_process(
            COMMAND \"${CMAKE_COMMAND}\" --build \"${CMAKE_BINARY_DIR}\" --target check_tla_models
            RESULT_VARIABLE _tla_models_result
        )
        if(NOT _tla_models_result EQUAL 0)
            message(FATAL_ERROR \"The check of the TLA+ models failed with exit code \${_tla_models_result}\")
        endif()
    ")

    install(DIRECTORY "${_pubsub_tla_output_dir}/"
        DESTINATION "${CMAKE_INSTALL_DOCDIR}/tla"
        OPTIONAL
    )
    message(STATUS "TLA+ counterexample pages: enabled, using ${_pubsub_tla_jar}")
elseif(NOT ENABLE_TLA_PAGES)
    message(STATUS "TLA+ counterexample pages disabled (ENABLE_TLA_PAGES=OFF)")
elseif(NOT Java_JAVA_EXECUTABLE)
    message(STATUS "TLA+ counterexample pages skipped: no Java runtime found")
else()
    message(STATUS "TLA+ counterexample pages skipped: tla2tools.jar not found "
                   "(set TLA2TOOLS_JAR, or place it in \$THIRDPARTY_DIR/tla2tools-1.8.0/)")
endif()

# ------------------------------------------------------------
# Python DSL generator install
# ------------------------------------------------------------
install(CODE "
    message(STATUS \"Installing Python DSL generator...\")
    execute_process(
        COMMAND \"${Python3_EXECUTABLE}\" -m pip install
            --prefix \"\${CMAKE_INSTALL_PREFIX}\"
            \"${CMAKE_SOURCE_DIR}/python\"
        RESULT_VARIABLE _pip_result
    )
    if(NOT _pip_result EQUAL 0)
        message(WARNING \"pip install failed with exit code \${_pip_result}\")
    endif()
")

# ------------------------------------------------------------
# DSL code generation
#
# Lifted out of applications/CMakeLists.txt so that targets in libraries/
# (such as the integration tests) can depend on the generated header in
# addition to the sample applications. Both sets of consumers add a
# dependency on fix_orders_generated and include FIX_DSL_INCLUDE_DIR.
# Output lands in ${CMAKE_BINARY_DIR}/generated_dsl -- never in the source tree.
# ------------------------------------------------------------
set(FIX_DSL_INCLUDE_DIR "${CMAKE_BINARY_DIR}/generated_dsl" CACHE INTERNAL "Where fix_orders.hpp lives")
set(FIX_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/fix_orders.hpp")

# The serialisation .dsl is itself generated -- a build artifact, never a source file -- by
# expanding a curated FIX data dictionary. The committed inputs are the DD XML and the message
# list below. It is generated into the build tree (${FIX_DSL_INCLUDE_DIR}); applications/pubsub.dsl
# `include`s it by filename, resolved via the generator's --include-dir search path (below), so no
# generated file lives in the source tree. See docs/fix/pdu_generation.md.
set(FIX_DD_SOURCE "${CMAKE_SOURCE_DIR}/applications/fix_orders.dd.xml")
set(FIX_DSL_GENERATED "${FIX_DSL_INCLUDE_DIR}/fix_orders.dsl")
set(FIX_DD_GENERATOR "${CMAKE_SOURCE_DIR}/python/tools/code_generators/generate_dd_to_dsl.py")
file(GLOB FIX_DD_GENERATOR_MODULES
    "${CMAKE_SOURCE_DIR}/python/dd_to_dsl/*.py"
    "${CMAKE_SOURCE_DIR}/python/fix_dictionary/*.py")

add_custom_command(
    OUTPUT "${FIX_DSL_GENERATED}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DD_GENERATOR}"
            --dd "${FIX_DD_SOURCE}"
            --message NewOrderSingle:1000
            --message OrderCancelRequest:1001
            --message ExecutionReport:1002
            --message OrderCancelReject:1003
            --output "${FIX_DSL_GENERATED}"
    DEPENDS "${FIX_DD_SOURCE}" "${FIX_DD_GENERATOR}" ${FIX_DD_GENERATOR_MODULES}
    COMMENT "Generating fix_orders.dsl from the FIX data dictionary"
    VERBATIM
)

set(FIX_DSL_GENERATOR "${CMAKE_SOURCE_DIR}/python/tools/code_generators/generate_cpp_from_dsl.py")
# The tool imports the python/dsl package; depend on those modules too so that a
# generator change (not just a .dsl change) regenerates the headers.
file(GLOB FIX_DSL_GENERATOR_MODULES "${CMAKE_SOURCE_DIR}/python/dsl/*.py")

add_custom_command(
    OUTPUT "${FIX_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --pdu-id-enum
            --namespace pubsub_itc_fw_app
            "${FIX_DSL_GENERATED}"
            --cpp "${FIX_DSL_GENERATED_HPP}"
    DEPENDS "${FIX_DSL_GENERATED}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating fix_orders.hpp from fix_orders.dsl"
    VERBATIM
)
add_custom_target(fix_orders_generated ALL
    DEPENDS "${FIX_DSL_GENERATED_HPP}"
)
# Run the coding-standards gate before code generation / compilation so a
# violation fails the build early rather than after a long C++ build.
add_dependencies(fix_orders_generated check_standards)

# Leader-follower protocol PDU header (no --pdu-id-enum: uses plain integer IDs 100-201).
set(VENUE_MESSAGES_DSL_SOURCE "${CMAKE_SOURCE_DIR}/libraries/pubsub_itc_fw/include/pubsub_itc_fw/venue_messages.dsl")
set(VENUE_MESSAGES_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/venue_messages.hpp")

add_custom_command(
    OUTPUT "${VENUE_MESSAGES_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${VENUE_MESSAGES_DSL_SOURCE}"
            --cpp "${VENUE_MESSAGES_DSL_GENERATED_HPP}"
    DEPENDS "${VENUE_MESSAGES_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating venue_messages.hpp from venue_messages.dsl"
    VERBATIM
)
add_custom_target(venue_messages_generated ALL
    DEPENDS "${VENUE_MESSAGES_DSL_GENERATED_HPP}"
)

# Authentication service protocol PDU header (plain integer IDs 500-503; no --pdu-id-enum).
set(AUTH_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/authentication.dsl")
set(AUTH_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/authentication.hpp")

add_custom_command(
    OUTPUT "${AUTH_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${AUTH_DSL_SOURCE}"
            --cpp "${AUTH_DSL_GENERATED_HPP}"
    DEPENDS "${AUTH_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating authentication.hpp from authentication.dsl"
    VERBATIM
)
add_custom_target(authentication_generated ALL
    DEPENDS "${AUTH_DSL_GENERATED_HPP}"
)

# Binary gateway session protocol PDU header (IDs 700-709; no --pdu-id-enum).
set(BINARY_SESSION_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/binary_session.dsl")
set(BINARY_SESSION_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/binary_session.hpp")

add_custom_command(
    OUTPUT "${BINARY_SESSION_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${BINARY_SESSION_DSL_SOURCE}"
            --cpp "${BINARY_SESSION_DSL_GENERATED_HPP}"
    DEPENDS "${BINARY_SESSION_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating binary_session.hpp from binary_session.dsl"
    VERBATIM
)
add_custom_target(binary_session_generated ALL
    DEPENDS "${BINARY_SESSION_DSL_GENERATED_HPP}"
)

# Matching engine book replication protocol PDU header (IDs 600-619).
set(ME_REPL_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/matching_engine/matching_engine_replication.dsl")
set(ME_REPL_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/matching_engine_replication.hpp")

add_custom_command(
    OUTPUT "${ME_REPL_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${ME_REPL_DSL_SOURCE}"
            --cpp "${ME_REPL_DSL_GENERATED_HPP}"
    DEPENDS "${ME_REPL_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating matching_engine_replication.hpp from matching_engine_replication.dsl"
    VERBATIM
)
add_custom_target(matching_engine_replication_generated ALL
    DEPENDS "${ME_REPL_DSL_GENERATED_HPP}"
)

# Matching engine test events (IDs 170-179): the outcome of an order, for the high availability tests only
# (docs/availability/test_events.md). The Python module is installed into lib/python beside the library's, for the
# tests' listener to decode the events with.
set(ME_TEST_EVENTS_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/matching_engine/matching_engine_test_events.dsl")
set(ME_TEST_EVENTS_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/matching_engine_test_events.hpp")
set(ME_TEST_EVENTS_PYTHON_DIR "${CMAKE_BINARY_DIR}/applications/matching_engine/python")
set(ME_TEST_EVENTS_DSL_GENERATED_PY "${ME_TEST_EVENTS_PYTHON_DIR}/matching_engine_test_events.py")

add_custom_command(
    OUTPUT "${ME_TEST_EVENTS_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${ME_TEST_EVENTS_DSL_SOURCE}"
            --cpp "${ME_TEST_EVENTS_DSL_GENERATED_HPP}"
    DEPENDS "${ME_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating matching_engine_test_events.hpp from matching_engine_test_events.dsl"
    VERBATIM
)
add_custom_command(
    OUTPUT "${ME_TEST_EVENTS_DSL_GENERATED_PY}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${ME_TEST_EVENTS_PYTHON_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${ME_TEST_EVENTS_DSL_SOURCE}"
            --python "${ME_TEST_EVENTS_DSL_GENERATED_PY}"
    DEPENDS "${ME_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating matching_engine_test_events.py from matching_engine_test_events.dsl"
    VERBATIM
)
add_custom_target(matching_engine_test_events_generated ALL
    DEPENDS "${ME_TEST_EVENTS_DSL_GENERATED_HPP}" "${ME_TEST_EVENTS_DSL_GENERATED_PY}"
)
install(FILES "${ME_TEST_EVENTS_DSL_GENERATED_PY}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/python")

# Sequencer test events (IDs 180-189), for the high availability tests only (docs/availability/test_events.md). The
# Python module is installed into lib/python beside the library's, for the tests' listener.
set(SEQ_TEST_EVENTS_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/sequencer/sequencer_test_events.dsl")
set(SEQ_TEST_EVENTS_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/sequencer_test_events.hpp")
set(SEQ_TEST_EVENTS_PYTHON_DIR "${CMAKE_BINARY_DIR}/applications/sequencer/python")
set(SEQ_TEST_EVENTS_DSL_GENERATED_PY "${SEQ_TEST_EVENTS_PYTHON_DIR}/sequencer_test_events.py")

add_custom_command(
    OUTPUT "${SEQ_TEST_EVENTS_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${SEQ_TEST_EVENTS_DSL_SOURCE}"
            --cpp "${SEQ_TEST_EVENTS_DSL_GENERATED_HPP}"
    DEPENDS "${SEQ_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating sequencer_test_events.hpp from sequencer_test_events.dsl"
    VERBATIM
)
add_custom_command(
    OUTPUT "${SEQ_TEST_EVENTS_DSL_GENERATED_PY}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${SEQ_TEST_EVENTS_PYTHON_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${SEQ_TEST_EVENTS_DSL_SOURCE}"
            --python "${SEQ_TEST_EVENTS_DSL_GENERATED_PY}"
    DEPENDS "${SEQ_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating sequencer_test_events.py from sequencer_test_events.dsl"
    VERBATIM
)
add_custom_target(sequencer_test_events_generated ALL
    DEPENDS "${SEQ_TEST_EVENTS_DSL_GENERATED_HPP}" "${SEQ_TEST_EVENTS_DSL_GENERATED_PY}"
)
install(FILES "${SEQ_TEST_EVENTS_DSL_GENERATED_PY}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/python")

# FIX gateway test events (IDs 190-208), for the high availability tests only (docs/availability/test_events.md). The
# Python module is installed into lib/python beside the library's, for the tests' listener.
set(GW_TEST_EVENTS_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/fix_order_gateway/fix_order_gateway_test_events.dsl")
set(GW_TEST_EVENTS_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/fix_order_gateway_test_events.hpp")
set(GW_TEST_EVENTS_PYTHON_DIR "${CMAKE_BINARY_DIR}/applications/fix_order_gateway/python")
set(GW_TEST_EVENTS_DSL_GENERATED_PY "${GW_TEST_EVENTS_PYTHON_DIR}/fix_order_gateway_test_events.py")

add_custom_command(
    OUTPUT "${GW_TEST_EVENTS_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${GW_TEST_EVENTS_DSL_SOURCE}"
            --cpp "${GW_TEST_EVENTS_DSL_GENERATED_HPP}"
    DEPENDS "${GW_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating fix_order_gateway_test_events.hpp from fix_order_gateway_test_events.dsl"
    VERBATIM
)
add_custom_command(
    OUTPUT "${GW_TEST_EVENTS_DSL_GENERATED_PY}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${GW_TEST_EVENTS_PYTHON_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${GW_TEST_EVENTS_DSL_SOURCE}"
            --python "${GW_TEST_EVENTS_DSL_GENERATED_PY}"
    DEPENDS "${GW_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating fix_order_gateway_test_events.py from fix_order_gateway_test_events.dsl"
    VERBATIM
)
add_custom_target(fix_order_gateway_test_events_generated ALL
    DEPENDS "${GW_TEST_EVENTS_DSL_GENERATED_HPP}" "${GW_TEST_EVENTS_DSL_GENERATED_PY}"
)
install(FILES "${GW_TEST_EVENTS_DSL_GENERATED_PY}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/python")

# Order activity recorder test events (ID 209), for the high availability tests only (docs/availability/test_events.md). The
# Python module is installed into lib/python beside the library's, for the tests' listener.
set(OAR_TEST_EVENTS_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/order_activity_recorder/order_activity_recorder_test_events.dsl")
set(OAR_TEST_EVENTS_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/order_activity_recorder_test_events.hpp")
set(OAR_TEST_EVENTS_PYTHON_DIR "${CMAKE_BINARY_DIR}/applications/order_activity_recorder/python")
set(OAR_TEST_EVENTS_DSL_GENERATED_PY "${OAR_TEST_EVENTS_PYTHON_DIR}/order_activity_recorder_test_events.py")

add_custom_command(
    OUTPUT "${OAR_TEST_EVENTS_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${OAR_TEST_EVENTS_DSL_SOURCE}"
            --cpp "${OAR_TEST_EVENTS_DSL_GENERATED_HPP}"
    DEPENDS "${OAR_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating order_activity_recorder_test_events.hpp from order_activity_recorder_test_events.dsl"
    VERBATIM
)
add_custom_command(
    OUTPUT "${OAR_TEST_EVENTS_DSL_GENERATED_PY}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${OAR_TEST_EVENTS_PYTHON_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${OAR_TEST_EVENTS_DSL_SOURCE}"
            --python "${OAR_TEST_EVENTS_DSL_GENERATED_PY}"
    DEPENDS "${OAR_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating order_activity_recorder_test_events.py from order_activity_recorder_test_events.dsl"
    VERBATIM
)
add_custom_target(order_activity_recorder_test_events_generated ALL
    DEPENDS "${OAR_TEST_EVENTS_DSL_GENERATED_HPP}" "${OAR_TEST_EVENTS_DSL_GENERATED_PY}"
)
install(FILES "${OAR_TEST_EVENTS_DSL_GENERATED_PY}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/python")

# The messages the two order activity recorder instances send each other besides their lease messages (ID 251); see the
# definition file. Only the C++ is generated: no Python program reads them.
set(OAR_PEER_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/order_activity_recorder/order_activity_recorder_peer.dsl")
set(OAR_PEER_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/order_activity_recorder_peer.hpp")
add_custom_command(
    OUTPUT "${OAR_PEER_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${OAR_PEER_DSL_SOURCE}"
            --cpp "${OAR_PEER_DSL_GENERATED_HPP}"
    DEPENDS "${OAR_PEER_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating order_activity_recorder_peer.hpp from order_activity_recorder_peer.dsl"
    VERBATIM
)
add_custom_target(order_activity_recorder_peer_generated ALL DEPENDS "${OAR_PEER_DSL_GENERATED_HPP}")

# Matching engine publisher test events (ID 246), for the high availability tests only (docs/availability/test_events.md). The
# Python module is installed into lib/python beside the library's, for the tests' listener.
set(MEP_TEST_EVENTS_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/matching_engine_publisher/matching_engine_publisher_test_events.dsl")
set(MEP_TEST_EVENTS_DSL_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/matching_engine_publisher_test_events.hpp")
set(MEP_TEST_EVENTS_PYTHON_DIR "${CMAKE_BINARY_DIR}/applications/matching_engine_publisher/python")
set(MEP_TEST_EVENTS_DSL_GENERATED_PY "${MEP_TEST_EVENTS_PYTHON_DIR}/matching_engine_publisher_test_events.py")

add_custom_command(
    OUTPUT "${MEP_TEST_EVENTS_DSL_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            "${MEP_TEST_EVENTS_DSL_SOURCE}"
            --cpp "${MEP_TEST_EVENTS_DSL_GENERATED_HPP}"
    DEPENDS "${MEP_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating matching_engine_publisher_test_events.hpp from matching_engine_publisher_test_events.dsl"
    VERBATIM
)
add_custom_command(
    OUTPUT "${MEP_TEST_EVENTS_DSL_GENERATED_PY}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${MEP_TEST_EVENTS_PYTHON_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${MEP_TEST_EVENTS_DSL_SOURCE}"
            --python "${MEP_TEST_EVENTS_DSL_GENERATED_PY}"
    DEPENDS "${MEP_TEST_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating matching_engine_publisher_test_events.py from matching_engine_publisher_test_events.dsl"
    VERBATIM
)
add_custom_target(matching_engine_publisher_test_events_generated ALL
    DEPENDS "${MEP_TEST_EVENTS_DSL_GENERATED_HPP}" "${MEP_TEST_EVENTS_DSL_GENERATED_PY}"
)
install(FILES "${MEP_TEST_EVENTS_DSL_GENERATED_PY}" DESTINATION "${CMAKE_INSTALL_LIBDIR}/python")

# The events the order activity recorder publishes outside the venue: the header that encodes them in Avro's binary
# encoding, and their Avro schema, which consumers decode them with. The namespace given to the schema is part of what
# consumers depend on, and must not change once a version of the schema has been released.
set(ORDER_EVENTS_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/order_activity_recorder/order_events.dsl")
set(ORDER_EVENTS_GENERATED_HPP "${FIX_DSL_INCLUDE_DIR}/order_events.hpp")
set(AVRO_SCHEMA_DIR "${CMAKE_BINARY_DIR}/generated_avro" CACHE INTERNAL "Where the Avro schemas of external topics live")

add_custom_command(
    OUTPUT "${ORDER_EVENTS_GENERATED_HPP}" "${AVRO_SCHEMA_DIR}/OrderEvent.avsc" "${AVRO_SCHEMA_DIR}/external_topics.toml"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            "${ORDER_EVENTS_DSL_SOURCE}"
            --namespace order_events
            --avro-encoder "${ORDER_EVENTS_GENERATED_HPP}"
            --avro-namespace com.pubsub.order_events
            --avro-schema-dir "${AVRO_SCHEMA_DIR}"
    DEPENDS "${ORDER_EVENTS_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating order_events.hpp and OrderEvent.avsc from order_events.dsl"
    VERBATIM
)
add_custom_target(order_events_generated ALL
    DEPENDS "${ORDER_EVENTS_GENERATED_HPP}" "${AVRO_SCHEMA_DIR}/OrderEvent.avsc" "${AVRO_SCHEMA_DIR}/external_topics.toml"
)
# scripts/release.py takes them from here, and scripts/deploy.py registers the schema with the schema registry.
install(FILES "${AVRO_SCHEMA_DIR}/OrderEvent.avsc" "${AVRO_SCHEMA_DIR}/external_topics.toml" DESTINATION schemas/declared)

# Pub/sub topic catalog: the generated Topic enum + pdu-id/topic membership table
# (topics_registry.hpp) and the human-readable catalog (topics_catalog.md). Both
# are generated from the index applications/pubsub.dsl, which `include`s
# fix_orders.dsl and the framework's venue_messages.dsl for the message/pdu-id definitions.
# Those includes are resolved via --include-dir ${FIX_DSL_INCLUDE_DIR} (fix_orders.dsl is
# generated into the build tree) and the framework's include directory, so the command depends
# on the index and on both files it includes.
set(PUBSUB_DSL_SOURCE "${CMAKE_SOURCE_DIR}/applications/pubsub.dsl")
set(PUBSUB_TOPICS_REGISTRY_HPP "${FIX_DSL_INCLUDE_DIR}/topics_registry.hpp")
set(PUBSUB_TOPICS_CATALOG_DIR "${CMAKE_BINARY_DIR}/generated_docs")
set(PUBSUB_TOPICS_CATALOG_MD "${PUBSUB_TOPICS_CATALOG_DIR}/topics_catalog.md")

add_custom_command(
    OUTPUT "${PUBSUB_TOPICS_REGISTRY_HPP}" "${PUBSUB_TOPICS_CATALOG_MD}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DSL_INCLUDE_DIR}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${PUBSUB_TOPICS_CATALOG_DIR}"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DSL_GENERATOR}"
            --namespace pubsub_itc_fw_app
            --include-dir "${FIX_DSL_INCLUDE_DIR}"
            --include-dir "${CMAKE_SOURCE_DIR}/libraries/pubsub_itc_fw/include/pubsub_itc_fw"
            "${PUBSUB_DSL_SOURCE}"
            --topics-registry "${PUBSUB_TOPICS_REGISTRY_HPP}"
            --topics-catalog "${PUBSUB_TOPICS_CATALOG_MD}"
    DEPENDS "${PUBSUB_DSL_SOURCE}" "${FIX_DSL_GENERATED}" "${VENUE_MESSAGES_DSL_SOURCE}" "${FIX_DSL_GENERATOR}" ${FIX_DSL_GENERATOR_MODULES}
    COMMENT "Generating topics_registry.hpp + topics_catalog.md from pubsub.dsl"
    VERBATIM
)
add_custom_target(topics_registry_generated ALL
    DEPENDS "${PUBSUB_TOPICS_REGISTRY_HPP}"
)

# ------------------------------------------------------------
# Build info generation (version, git SHA/branch, build datetime)
# ------------------------------------------------------------
set(BUILD_INFO_OUTPUT_DIR "${CMAKE_BINARY_DIR}/generated_build_info")
set(BUILD_INFO_INCLUDE_DIR "${BUILD_INFO_OUTPUT_DIR}" CACHE INTERNAL "Directory containing generated BuildInfo.hpp")

add_custom_target(build_info_generated ALL
    COMMAND ${CMAKE_COMMAND} -E make_directory "${BUILD_INFO_OUTPUT_DIR}/pubsub_itc_fw"
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_DIR=${CMAKE_SOURCE_DIR}
        -DOUTPUT_DIR=${BUILD_INFO_OUTPUT_DIR}
        -DPROJECT_VERSION=${PROJECT_VERSION}
        -P ${CMAKE_SOURCE_DIR}/cmake/GenerateBuildInfo.cmake
    COMMENT "Generating BuildInfo.hpp"
    VERBATIM
)

# ------------------------------------------------------------
# FIX dictionary header generation (tag numbers, message types, enumerated
# values, tag->name table, and DATA/LENGTH field pairing) for the fix_codec
# library. Generated from the QuickFIX-style FIX XML dictionaries by the
# pure-Python generator; the header lands in the build tree under a fix_codec/
# subdir so consumers include it as <fix_codec/fix_dictionary.hpp>, matching the
# library's hand-written headers. Never written into the source tree.
# ------------------------------------------------------------
set(FIX_DICT_INCLUDE_DIR "${CMAKE_BINARY_DIR}/generated_fix" CACHE INTERNAL "Where fix_dictionary.hpp lives")
set(FIX_DICT_GENERATED_HPP "${FIX_DICT_INCLUDE_DIR}/fix_codec/fix_dictionary.hpp")
set(FIX_DICT_GENERATOR "${CMAKE_SOURCE_DIR}/python/tools/code_generators/generate_fix_dictionary.py")
set(FIX_DICT_SOURCES
    "${CMAKE_SOURCE_DIR}/libraries/fix_codec/data_dictionary/FIXT11.xml"
    "${CMAKE_SOURCE_DIR}/libraries/fix_codec/data_dictionary/FIX50SP2.xml")
# Regenerate when the generator package modules change, not just the XML.
file(GLOB FIX_DICT_GENERATOR_MODULES "${CMAKE_SOURCE_DIR}/python/fix_dictionary/*.py")

add_custom_command(
    OUTPUT "${FIX_DICT_GENERATED_HPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${FIX_DICT_INCLUDE_DIR}/fix_codec"
    COMMAND ${GENERATOR_PYTHON} "${FIX_DICT_GENERATOR}"
            ${FIX_DICT_SOURCES}
            --namespace fix_codec
            --output "${FIX_DICT_GENERATED_HPP}"
    DEPENDS ${FIX_DICT_SOURCES} "${FIX_DICT_GENERATOR}" ${FIX_DICT_GENERATOR_MODULES}
    COMMENT "Generating fix_dictionary.hpp from FIX XML data dictionaries"
    VERBATIM
)
add_custom_target(fix_dictionary_generated ALL
    DEPENDS "${FIX_DICT_GENERATED_HPP}"
)
# Run the coding-standards gate before generation so a violation fails early.
add_dependencies(fix_dictionary_generated check_standards)

# Each test program's tests are listed for ctest by gtest_discover_tests, which runs the program with --gtest_list_tests.
# Under ThreadSanitizer the program cannot be run at build time to do that, because it needs address randomisation turned
# off, with setarch -R, so the listing waits until the tests are run. In a coverage build the program is compiled without
# optimisation, and when it exits it adds its counts to the files of counts that earlier runs left. For the largest test
# programs that has been seen to take longer than the 5 seconds gtest_discover_tests allows by default, and then the
# listing fails and the build with it, so a coverage build allows 60 seconds. Every test program is listed through this
# function, and any further arguments are passed on to gtest_discover_tests.
include(GoogleTest)
function(discover_project_tests target)
    set(discovery_arguments "")
    if(ENABLE_TSAN)
        list(APPEND discovery_arguments DISCOVERY_MODE PRE_TEST)
    endif()
    if(ENABLE_COVERAGE)
        list(APPEND discovery_arguments DISCOVERY_TIMEOUT 60)
    endif()
    gtest_discover_tests(${target} ${discovery_arguments} ${ARGN})
endfunction()

# ------------------------------------------------------------
# Add the libraries
# ------------------------------------------------------------
add_subdirectory(libraries/tell_the_test)
add_subdirectory(libraries/pubsub_itc_fw)
add_subdirectory(libraries/scram_crypto)
add_subdirectory(libraries/fix_codec)
add_subdirectory(libraries/heap_allocation_count)
add_subdirectory(libraries/external_messaging)

# ------------------------------------------------------------
# Tests and performance harnesses
# ------------------------------------------------------------
add_subdirectory(libraries/pubsub_itc_fw/tests_common)
add_subdirectory(libraries/pubsub_itc_fw/tests)
add_subdirectory(libraries/pubsub_itc_fw/performance)
add_subdirectory(libraries/pubsub_itc_fw/benchmarks)
add_subdirectory(libraries/pubsub_itc_fw/integration_tests)
add_subdirectory(applications)

# A test and a measurement program are full of threads and fixtures whose results the test or the program's main function
# reads straight from their data members once they have finished. The two checks below ask for every such member to be
# private, with an accessor, which in a test adds code and makes it no clearer, so they are turned off for every target
# whose name ends in _tests or _test, and for every target whose source files are all in a directory of tests or
# measurement programs: one named tests, integration_tests, tests_common, performance or benchmarks. A test target that
# also compiles an application's own source files does not lose the checks on them, because the application's own
# target compiles them too. The checks stay on for the libraries and the programs a deployment runs. A target's
# clang-tidy command is a copy of CMAKE_CXX_CLANG_TIDY made when the target is defined, so it is changed here, once every
# directory has been added, by visiting every target in the build.
function(turn_off_clang_tidy_checks_in_test_targets directory)
    get_property(targets DIRECTORY "${directory}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(target IN LISTS targets)
        get_target_property(target_type ${target} TYPE)
        if(target_type STREQUAL "INTERFACE_LIBRARY" OR target_type STREQUAL "UTILITY")
            continue()
        endif()
        get_target_property(target_clang_tidy ${target} CXX_CLANG_TIDY)
        if(NOT target_clang_tidy)
            continue()
        endif()
        get_target_property(target_source_directory ${target} SOURCE_DIR)
        get_target_property(target_sources ${target} SOURCES)
        # Sources the build generates are in the build directory, and say nothing about what the target is.
        set(sources_in_the_tree 0)
        set(sources_elsewhere 0)
        foreach(source IN LISTS target_sources)
            cmake_path(ABSOLUTE_PATH source BASE_DIRECTORY "${target_source_directory}" OUTPUT_VARIABLE source_path)
            cmake_path(IS_PREFIX CMAKE_BINARY_DIR "${source_path}" source_is_generated)
            if(source_is_generated)
                continue()
            endif()
            if(source_path MATCHES "/(tests|integration_tests|tests_common|performance|benchmarks)/")
                math(EXPR sources_in_the_tree "${sources_in_the_tree} + 1")
            else()
                math(EXPR sources_elsewhere "${sources_elsewhere} + 1")
            endif()
        endforeach()
        if(target MATCHES "_tests?$" OR (sources_in_the_tree GREATER 0 AND sources_elsewhere EQUAL 0))
            list(TRANSFORM target_clang_tidy REPLACE "^--checks=(.*)$"
                 "--checks=\\1,-cppcoreguidelines-non-private-member-variables-in-classes,-misc-non-private-member-variables-in-classes")
            set_target_properties(${target} PROPERTIES CXX_CLANG_TIDY "${target_clang_tidy}")
        endif()
    endforeach()
    get_property(subdirectories DIRECTORY "${directory}" PROPERTY SUBDIRECTORIES)
    foreach(subdirectory IN LISTS subdirectories)
        turn_off_clang_tidy_checks_in_test_targets("${subdirectory}")
    endforeach()
endfunction()

if(ENABLE_CLANG_TIDY AND CLANG_TIDY_FIX_CHECK STREQUAL "")
    turn_off_clang_tidy_checks_in_test_targets("${CMAKE_SOURCE_DIR}")
endif()
