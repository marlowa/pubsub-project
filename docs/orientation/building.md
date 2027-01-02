# Building

> **One thing the build cannot do for you.** The filesystem holding the sequencer's log must be
> mounted `lazytime`, or the venue stalls for hundreds of milliseconds at a time under load. It
> is a mount option, not a build or configuration setting, and the sequencer warns at startup
> when it is missing. See [filesystem requirements](../operations/filesystem_requirements.md).


`build.sh` is a thin wrapper that sets the third-party environment variables for the detected
platform and then calls `build.py`, which does the work: configure, compile, run the test suites,
generate coverage or Doxygen if asked, and install into a staging directory.

**For the whole developer loop, use `scripts/devsetup.sh`**, which builds, makes a release, deploys
it and tests it. Running `build.sh` and then deploying skips the release step. This page covers the
build itself.

```bash
./scripts/build.sh                       # normal build, all tests, install into installed/
./scripts/build.sh --no-java             # skip the Maven build
./scripts/build.sh --no-tests            # compile and install only
./scripts/build.sh --coverage --coverage-report
./scripts/build.sh --asan
./scripts/build.sh --tsan
./scripts/build.sh --valgrind
./scripts/build.sh --compiler clang-14   # build with clang-14 into build-clang-14/
./scripts/build.sh --keep-going          # compile everything that compiles, and report every error
```

**The Java programs need JDK 21, and build with any Maven from 3.5.4.** RHEL8 has JDK 21 and still has Maven 3.5.4, so a Maven plugin that
needs a later Maven must not be used. Two are held at an older version for that reason, and each says so in the `pom.xml` files: the shade
plugin at 3.2.4, and the SpotBugs plugin at 4.8.3.1, which is given the analysis of SpotBugs 4.8.6. To build one of the programs
with that pair of versions, run `mvn clean package` for it in the Rocky Linux 8 image.

**librdkafka, the Kafka client library, is needed by every build.** The version is 2.15.1, and the build scripts name it in the
environment variable `RDKAFKA_VERSION`, as they name the version of every other third-party library. CMake stops if that version is
not in `installed/librdkafka/` under `THIRDPARTY_DIR`. `scripts/build_librdkafka.sh` builds it from an unpacked release, with no
network. It needs the development packages of zlib, zstd, curl and OpenSSL: `zlib1g-dev`, `libzstd-dev`, `libcurl4-openssl-dev` and
`libssl-dev` on Mint, and `zlib-devel`, `libzstd-devel`, `libcurl-devel` and `openssl-devel` on Rocky 8. Before changing the version, run `scripts/kafka_client_test.py` with the new one, which its `--librdkafka` option names:
it finds out whether the library can lose events.

**The order activity recorder uses libcurl itself,** to ask the schema registry about its schema when it starts. CMake finds the
operating system's own libcurl, whatever its version. The project never builds libcurl.

**The part of the venue that publishes to Kafka is built unless `ENABLE_KAFKA` is off.** `cmake . -DENABLE_KAFKA=OFF` leaves it out, and the
order activity recorder then offers only its implementation for tests. The ThreadSanitizer build includes it. That works because
`scripts/build_librdkafka.sh` builds librdkafka without C11 threads: ThreadSanitizer does not see threads started with C11's
`thrd_create`, and a program crashes inside ThreadSanitizer in the first of them to allocate memory. librdkafka itself is not built
with ThreadSanitizer, so races inside it are not looked for.

**The order activity recorder's tests with a real Kafka are run by hand,** because they need an unpacked Kafka release and Java 21. The
build makes the test program but does not run it. Run them after changing anything in `libraries/external_messaging` or
`applications/order_activity_recorder`, and with every new version of librdkafka:

```bash
./scripts/kafka_recorder_test.py --kafka <directory of an unpacked Kafka release>
```

**Logging in to Kafka with Kerberos is left out of the normal build.** It needs a second build of librdkafka, which needs Cyrus SASL's
development package, and the tests need a Kerberos server. On Mint the packages are `libsasl2-dev`, `krb5-kdc`, `krb5-admin-server` and `krb5-user`; on Rocky 8
they are `cyrus-sasl-devel`, `cyrus-sasl-gssapi`, `krb5-server` and `krb5-workstation`. Use a build directory of its own for it. The versions of the other
libraries have to be in the environment, as `scripts/devsetup.sh` sets them:

```bash
./scripts/build_librdkafka.sh --kerberos <directory of an unpacked librdkafka release>
cmake -S . -B build-kerberos -DCMAKE_BUILD_TYPE=Release -DENABLE_KAFKA_KERBEROS=ON
cmake --build build-kerberos --parallel --target external_messaging_tests order_activity_recorder order_activity_recorder_kafka_test
./scripts/kafka_recorder_test.py --kafka <directory of an unpacked Kafka release> --kerberos --build build-kerberos --tests '*Kerberos*'
```

The tests run a Kerberos server of their own, which needs no special permission, and do not use the machine's `/etc/krb5.conf`. One of them
prints how many SIGCHLD signals librdkafka's renewals caused (section 10.2 of
[oar_external_stream.md](../pubsub/oar_external_stream.md#oar_external_stream)).

**The tests of what a deployment does to Kafka and to the schema registry are run by hand too.** They also need an unpacked Apicurio Registry release,
Java 21 and Apache httpd: the packages `openjdk-21-jre-headless`, `apache2` and `apache2-utils` on Mint, and `java-21-openjdk-headless`, `httpd`, `httpd-tools`
and `mod_ssl` on Rocky 8. Run them after changing `scripts/kafka_administration.py`, `scripts/schema_registry.py`,
`scripts/development_kafka.py`, `scripts/development_schema_registry.py` or the recorder's configuration file. Run the second also after changing how
the recorder checks its schema, and the third after changing `java/order-event-checker`, which holds the order event checker and the order viewer:

```bash
./scripts/kafka_deployment_test.py --kafka <directory of an unpacked Kafka release> --apicurio <directory of an unpacked Apicurio release>
./scripts/schema_registry_test.py --kafka <directory of an unpacked Kafka release> --apicurio <directory of an unpacked Apicurio release>
./scripts/order_event_checker_test.py --kafka <directory of an unpacked Kafka release> --apicurio <directory of an unpacked Apicurio release>
```

**Apache Avro's C++ library is needed only by tests.** They decode the events the order activity recorder is to publish with Avro's own
library, to check the venue's encoder. `scripts/build_avro_cpp.sh` builds it from a release tarball, with no network. To build on a
machine that lacks it, without those tests, set its version to nothing: `AVRO_CPP_VERSION= ./scripts/build.sh`.

**The build checks the schemas of the events published outside the venue** against the versions already released, in
`schemas/released/`, and fails if a change would leave a consumer unable to read them. The rules, and how a version is released, are in
section 6 of [oar_external_stream.md](../pubsub/oar_external_stream.md). Part of the check uses Avro's Java library, which Maven
fetches like the other Java programs' libraries; `--no-java` leaves that part out.

---

## Build flavours

| Flag | Effect |
|---|---|
| *(none)* | `-O2`, the configuration that ships |
| `--coverage` | `-O0 -g --coverage -fprofile-arcs -ftest-coverage -fno-inline` |
| `--asan` | `-fsanitize=address -fno-omit-frame-pointer` |
| `--tsan` | `-fsanitize=thread`, lock-free optimisations disabled |
| `--valgrind` | `USING_VALGRIND` defined, lock-free optimisations disabled |
| `--debug` | `CMAKE_BUILD_TYPE=Debug`, with the thread-ownership checks compiled in |
| `--compiler NAME` | Builds with the named C compiler and its C++ partner, for example `clang-14` and `clang++-14` |

`--asan` and `--tsan` are mutually exclusive; `build.py` rejects the combination.

**What changes when the tests run in the `--tsan` build.** Every test program is run under `setarch <machine> -R`,
which turns address randomisation off for that one program. ThreadSanitizer stops a program before `main`, with
"unexpected memory mapping", if the kernel loads it outside the addresses ThreadSanitizer expects, which happens on
kernels configured for more randomisation than the Linux default, such as Ubuntu's; RHEL 8 and RHEL 9 use the default.
Tests whose outcome ThreadSanitizer itself decides skip themselves there, and GoogleTest prints each skip with its
reason: ThreadSanitizer ignores `mlock`, so the tests that lock memory cannot pass. Tests with limits on time, speed or
page faults use limits measured under ThreadSanitizer, which makes a program several times slower.
`libraries/pubsub_itc_fw/tests_common/include/pubsub_itc_fw/tests_common/SanitizerBuild.hpp` says whether a
program was built with ThreadSanitizer or with AddressSanitizer.

**What changes when the tests run in the `--asan` build.** AddressSanitizer ignores `mlock` too, so the same tests
that lock memory skip themselves, with the same reason. GCC's warning that a value "may be used uninitialized" is
turned off in this build only, because AddressSanitizer's checking code makes GCC 13 give it falsely, in one file
after another; every other build keeps it as an error.

**`--keep-going`** is not a flavour: it makes the build carry on past a file that does not compile, so that one
build reports every error. The build still fails at the end if anything did not compile.

**`--compiler NAME` builds into `build-NAME/` and stages into `installed-NAME/`.** CMake records the compiler in a
build directory's cache and will not change it there, so each compiler needs a build directory of its own, and the
default build in `build/` and `installed/` is never touched. Three things to know about building with clang-14 on
Linux Mint 22:

- clang uses gcc's C++ library, and picks the newest gcc it finds, which is gcc 14 even though the default compiler
  is gcc 13. It then needs the package `libstdc++-14-dev`, or it cannot link even an empty program
  (`cannot find -lstdc++`).
- The language mode is the same as gcc's: `-std=c++17` with GNU extensions off, `-pedantic` and `-Werror`. clang
  refuses some code that gcc accepts in that mode, such as a lambda capturing a structured binding, which C++17 does
  not allow and gcc accepts without a warning. A clang build is the check for those.
- The two FIX codec performance tests that compare parsing and validation with framing are calibrated for gcc's
  code. Built with clang-14 the ratios were 11.2 and 18.9 against limits of 9 and 18, so pass
  `--no-performance-tests` with `--compiler clang-14`.

Clang builds are for Linux Mint only; the Rocky 8 build uses gcc.

**`--debug` is a flavour of its own** (below): a Debug build uses `build-debug/` and stages into
`installed-debug/`, so it never replaces the release libraries and programs in `installed/`.

---

## You do not need to clean between flavours

This is worth stating plainly, because the opposite is a natural assumption and it costs real
time: **switching instrumentation in an existing build directory recompiles correctly. There is no
need to delete the build directory first.**

The reasoning that suggests otherwise is that `a.o` is newer than `a.cpp`, so `make` will skip it
and link a stale, uninstrumented object. That reasoning is sound for a build system that does not
track compile flags -- hand-written makefiles among them -- but CMake's Makefile generator does
track them. Every object rule carries `flags.make` as a prerequisite:

```
.../pubsub_itc_fw.dir/src/CpuRegistry.cpp.o: .../pubsub_itc_fw.dir/flags.make
```

`flags.make` holds the `CXX_FLAGS` line and is rewritten at configure time. Change flavour and its
content and mtime change, so every object that depends on it is out of date and is recompiled.
Because the instrumentation options are applied with `add_compile_options()` at global scope in the
top-level `CMakeLists.txt`, this holds for every target rather than only some.

Measured 2026-07-26, one build directory, reconfigured in place and rebuilt with no cleaning:

| | before | after `cmake . -DENABLE_COVERAGE=ON` |
|---|---|---|
| object path | `.../src/CpuRegistry.cpp.o` | identical |
| gcov symbols in the object | 0 | **903** |
| md5 | `42b23a1b3e06` | `05a60649261a` |

Same path, new content. The object is rebuilt where it already was.

**This remains true, and it is the reason the per-flavour build directory below is a convenience
rather than a correctness measure.** If you point two flavours at one directory -- by passing
`--build-dir` explicitly -- what you get back is correct. It simply costs a full rebuild each way.

---

## Each flavour builds in its own directory

A plain build uses `build/`. An instrumented one uses `build-coverage/`, `build-asan/`,
`build-tsan/` or `build-valgrind/`, combined flavours concatenating, plus a platform tag off the
ordinary dev host. This is derived from the flags, so there is nothing to remember; `build-*/` is
gitignored. An explicit `--build-dir` is obeyed verbatim and overrides all of it, which is how
`release_check.py` keeps its container build in `build-rocky/`.

The build directory and the staging directory are named from **one** shared `flavour_suffix()`, so
`build-coverage/` and `installed-coverage/` cannot drift apart. They were derived separately once,
and only the staging one was automatic -- so a coverage build whose caller forgot `--build-dir` put
instrumented objects into `build/` while dutifully staging them to `installed-coverage/`.

Given the section above, the cost of that mistake was never a wrong build; it was two full
rebuilds, for a mistake with no visible symptom until you noticed the clock.

---

## Instrumented builds stage into their own directory

A normal build installs into `installed/`. An instrumented build installs into
`installed-coverage/`, `installed-asan/`, `installed-tsan/` or `installed-valgrind/`, and a Debug build into
`installed-debug/` (combined flavours concatenate). `installed-*/` is gitignored.

This separation matters more than it first appears, and **a separate `--build-dir` does not provide
it** -- the install prefix is independent of the build directory, so before this was added a
coverage build with its own build directory still replaced the libraries in `installed/`.

The reason it matters is the interaction between `LD_LIBRARY_PATH` and `RUNPATH`. The developer
profile sets `LD_LIBRARY_PATH` to `installed/lib`, and `LD_LIBRARY_PATH` takes precedence over a
binary's `RUNPATH`. So whatever sits in `installed/lib` is what `devenv.py`, `perf_run.py`,
`ha_test.py`, `auth_service_test.py` and `fix_capture_test.py` all load. An instrumented library
installed there becomes what every one of those tools runs against.

The dangerous case is not coverage but performance. A coverage library is `-O0` with inlining
disabled and roughly 10% larger; a `perf_run.py` executed after a coverage build would produce
figures that mean nothing, with nothing in its output to indicate why.

A `--debug` build is kept apart for the same reason, although it is not instrumented: its programs are much slower
than the release ones, so a latency measured with them says nothing about the venue.

To run the system deliberately instrumented, name the prefix. `perf_run.py` and `ha_test.py` take
it as a positional argument; `devenv.py` reads it from the environment file instead, so point one
at the instrumented tree:

```bash
./scripts/build.sh --asan
./scripts/perf_run.py installed-asan
./scripts/ha_test.py --scenario 1 installed-asan

# for devenv.py: copy environments/dev.toml, set install_dir = "installed-asan"
./scripts/devenv.py --env environments/dev-asan.toml start
```

Under valgrind, use `callgrind_run.py`, which is built for it -- callgrind runs the guest in an
instrumentation virtual machine some twenty to fifty times slower, so it establishes readiness by
polling component logs rather than by sleeping.

---

## Tests run against the library just built

For the same `LD_LIBRARY_PATH` reason, `build.py` prepends the build tree to `LD_LIBRARY_PATH` for
every test binary it runs (`test_environment()`). Without that, the test suites would exercise the
library in `installed/lib` -- that is, the *previous* build's library, since the install step runs
after the tests -- and a change to a library `.cpp` could be validated against the old `.so` and
pass.

The same applies to coverage: the `.gcda` files are written by the instrumented objects that are
actually loaded, so if the uninstrumented installed library were loaded instead, the report would
show nothing for `libraries/pubsub_itc_fw`.

If you run a test binary by hand rather than through `build.py`, set `LD_LIBRARY_PATH` yourself:

```bash
LD_LIBRARY_PATH=$PWD/build/libraries/pubsub_itc_fw \
    ./build/libraries/pubsub_itc_fw/tests/pubsub_itc_fw_tests
```

---

## The documentation build, and why the Doxyfile is not used directly on RHEL8

This is worth reading before touching anything Doxygen-related, because there is more
machinery here than the single committed `Doxyfile` suggests.

**On RHEL8 the committed Doxyfile is not the file Doxygen runs.** `CMakeLists.txt` sets
`DOXYGEN_DISABLE_DOT` ON by default for the el8 family (rhel, rocky, centos, almalinux with
`VERSION_ID=8`), and in that case generates `${CMAKE_BINARY_DIR}/Doxyfile.nodot`:

```
@INCLUDE = <source>/Doxyfile
HAVE_DOT            = NO
COLLABORATION_GRAPH = NO
INCLUDE_GRAPH       = NO
INCLUDED_BY_GRAPH   = NO
GRAPHICAL_HIERARCHY = NO
DIRECTORY_GRAPH     = NO
```

Doxygen applies configuration lines top to bottom with the last assignment winning, so the
generated file overrides the included one. The committed `Doxyfile` stays untouched, and hosts
with dot run it verbatim. Consequences of the no-dot path:

- Documentation builds much faster on RHEL8, which is the point.
- Built-in class inheritance diagrams still appear; every dot-generated graph does not.
- **The clickable architecture map is not rendered at all** -- it is a `\dotfile` graph. Its
  post-build link checker, `scripts/check_architecture_map.py`, therefore only runs on the
  dot-enabled path.

To force either behaviour regardless of platform, configure with `-DDOXYGEN_DISABLE_DOT=ON`
or `=OFF`.

**Doxygen runs at install time, not only via `--doxygen`.** `ENABLE_DOXYGEN` defaults ON and an
`install(CODE ...)` hook builds the `doxygen_docs` target during `cmake --install`. The
`--doxygen` and `--doxygen-only` flags to `build.py` are an *additional* explicit run.

**WARN_AS_ERROR does not work on doxygen 1.8.14.** The Doxyfile sets
`WARN_AS_ERROR = FAIL_ON_WARNINGS`, which is a doxygen 1.9 value. On the 1.8.14 that RHEL8
ships, it is rejected -- `argument 'FAIL_ON_WARNINGS' for option WARN_AS_ERROR is not a valid
boolean value` -- and falls back to `NO`. So **on RHEL8 the documentation build never fails,
whatever it emits.** Measured in the Rocky 8 container on 2026-07-26: the same tree that
produces zero diagnostics on doxygen 1.9.8 produces **474 warnings and exit 0** on 1.8.14,
mostly `found subsection command outside of section context` from the older markdown handling
of `##`/`###` headings. That backlog is not addressed; it is recorded here so nobody mistakes
a green RHEL8 docs build for a clean one.

The architecture-map checker exists precisely because of this gap -- its comment says doxygen
1.8.14 does not fail on an unresolved `\ref` inside a dot URL -- but it only runs where dot is
enabled, so it does not cover RHEL8 either.

**Cost.** One second for a clean run on the development workstation with dot and 151 generated
images, and one second in the Rocky 8 container on 1.8.14 without dot. Documentation is not what
makes a build slow.

**Validating the RHEL8 documentation path** needs doxygen and graphviz in the container. They are
installed by the Dockerfile from the `powertools` repo, which is disabled by default and is where
Rocky 8 keeps doxygen (RHEL8 calls the equivalent repo
`codeready-builder-for-rhel-8-*-rpms`). To run just the docs there:

```bash
docker run --rm --entrypoint bash -v "$PWD":/workspace:ro pubsub-rhel8:latest \
    -lc '( cat Doxyfile; echo "OUTPUT_DIRECTORY=/tmp/dox"; echo "WARN_AS_ERROR=NO" ) | doxygen -'
```

**`WARN_AS_ERROR=NO` is required there and is not a workaround for bad documentation.** 1.8.14
maps a markdown `##` to `\subsection` and `###` to `\subsubsection`, and requires each to sit
inside the level above; it will not infer that from a page title. Every document written with
markdown headings therefore produces warnings under it -- 893 across the tree, 771 of them that
one complaint. The documents are correct and 1.9.8 builds them with none. See BUG-0050.

**No anchor links to a heading slug.** A markdown `[text](#anchor)` link becomes a
`\ref anchor` command, and a GitHub-style heading slug is not a label Doxygen knows, so it is an
error under `WARN_AS_ERROR`. `MARKDOWN_ID_STYLE = GITHUB` does not exist in 1.8.14. This holds
inside a document as much as across documents: `[Implementation order](#implementation-order)`
fails exactly as a cross-document citation of a slug would.

**Give the target heading an explicit `{#label}` and link to that**, which resolves under both
Doxygen and GitHub, whether the citation comes from this document or another one. Naming the
section in bold and dropping the link is the alternative, and it is the right answer only when the
link was not earning its place. The cost
is that GitHub has no such extension and renders the braces literally in the heading, so pay it
only where it buys something. `docs/availability/design_notes.md` is the worked example: seven of
its nineteen sections carry a label because `ArbiterThread`, `MatchingEngineThread`,
`SequencerThread`, `launch.py` and the bug list cite them, and those citations used to be section
numbers -- which is why that document has sections 11a to 11e, since inserting a real section 12
would have renumbered every one of them. The other twelve sections have no label and are referred
to in prose.

**`scripts/check_docs.py` catches a violation of either rule, since 2026-08-28.** It used to
accept a GitHub heading slug as a valid anchor and to enumerate documents with `git ls-files`, so
it passed all sixty-eight documents while ten references across six of them were failing the build,
and it could not see an untracked file at all. Both are fixed: it now rejects what Doxygen rejects
and reads the working tree. See [BUG-0063](../bug_list.md#bug_0063).

Building the documentation is still the authority, because it is Doxygen's opinion that decides.
What changed is that a clean `check_docs.py` is now evidence rather than reassurance -- and it
answers in a second, where the build answers one warning at a time.

---

## The TLA+ counterexample pages {#tla_pages}

The install step also reruns the counterexamples recorded for the leadership design, which is specified
in TLA+ in `docs/availability/tla/MajorityLeaseHA.tla`, and for its rule 11, which keeps a follower that
is behind from leading and is specified in `docs/availability/tla/FollowerBehindHA.tla`. It is done by
`scripts/tla_trace_pages.py`, attached to the install through an `install(CODE ...)` hook in the same way
as Doxygen, and it takes a few seconds.

Each counterexample is a run of the model checker TLC with one rule of the design removed or changed,
in which TLC finds a sequence of events that breaks a property. It is the evidence that the rule is
needed. For each one the script runs TLC, checks that the expected property is reported broken, and turns
TLC's output into a table of states and a plain English caption for every step. It then writes:

- one text file per counterexample, a table of states;
- `majority_lease_counterexamples.html`, a single self-contained page that steps through those of
  `MajorityLeaseHA.tla`, with a diagram of the three voters, the messages in flight, and each voter's
  promises and leases. The counterexamples of `FollowerBehindHA.tla` are text traces only.

Both go into `build/tla_pages/` and are installed into the documentation directory under `tla/`, beside
the Doxygen output. The page opens directly in a browser. It asks Google Fonts for its typefaces and uses
the browser's own fonts where there is no network.

**The install fails if:**

- a counterexample no longer breaks the property it is listed against. That means the specification has
  changed in a way that no longer shows what `docs/availability/tla/findings.md` section 2 or 3 says it
  shows.
  Each run allows only the failures its counterexample needs, so this is reported within about two minutes;
- a committed safety trace in `docs/availability/tla/traces/` differs from what TLC now produces. After
  a deliberate change to the specification, run
  `scripts/tla_trace_pages.py --output-dir build/tla_pages --update-traces` and commit the new traces.
  The two liveness traces are not compared, because TLC reports one of several loops that break a liveness
  property and which one varies from run to run;
- a constant listed for a counterexample does not appear in its specification's `.cfg` file, which is how
  a misspelt name is caught instead of silently leaving the default in place.

**The models that must hold are checked too.** The install step then runs `scripts/check_tla_models.py`, which runs every TLA+
configuration that finishes within minutes: those of the framework's allocators, queues and hand-over in `docs/framework/tla/`, and
the liveness check of a stalled matching engine in `docs/availability/tla/`. The install fails if one that must hold breaks a property or
visits a different number of states from the one the findings give, or if one made to fail no longer breaks its property. The first
run takes a few minutes. After that, a configuration is run again only when its specification, the configuration itself or
`tla2tools.jar` has changed.

Three configurations of the leadership design take from about twenty minutes to an hour, and are run by hand:
`MajorityLeaseHA.cfg`, `FollowerBehindHA.cfg` and `EngineStallHA.cfg`. `docs/availability/tla/findings.md` records the checksum of the files
each was run with, and `scripts/check_doc_claims.py` fails when one of those files has changed since. The run then has to be
repeated, and its result and the new checksum recorded.

**What it needs.** Java 11 or later, and `tla2tools.jar` from release 1.8.0 of the TLA+ tools, published
at `https://github.com/tlaplus/tlaplus/releases`. The jar is taken from `-DTLA2TOOLS_JAR`, then the
`TLA2TOOLS_JAR` environment variable, then `$THIRDPARTY_DIR/tla2tools-1.8.0/tla2tools.jar`. On a host with
no network, copy the jar there by hand. Without Java or the jar the step is skipped and CMake says why;
`-DENABLE_TLA_PAGES=OFF` turns it off. The `--skip-tla` option to `scripts/build.py` and
`scripts/devsetup.py` passes that setting through the build. The Rocky 8 container downloads the pinned
release and checks its SHA-256 checksum, and sets `TLA2TOOLS_JAR`.

**The release is pinned** because a different release of TLC can report a different, equally valid
counterexample for the same run, and then the committed traces would no longer match. A newer release
means rerunning with `--update-traces` and checking that each counterexample's summary still describes
what the new trace shows.

**To add a counterexample**, add an entry to `COUNTEREXAMPLES` in the script: the constants to change,
the specification and property to check, the property TLC must report broken, and the title, change and
summary the page shows. Run the script with `--update-traces` and commit the new trace. The captions are
written for the variables of `MajorityLeaseHA.tla`, so a counterexample from another specification needs
caption rules of its own first. The page's layout is `scripts/tla_trace_page.html`.

## Coverage reports

```bash
./scripts/build.sh --coverage --coverage-report
```

Output lands in `<build-dir>/coverage_html/index.html`. `gcovr` captures, the tracefile is
rewritten, and `genhtml` renders. Application code, tests, third-party code and benchmark
`performance/` mains are excluded; the report covers the framework libraries.

### The coverage baseline

```bash
./scripts/build.sh --coverage --coverage-report
python3 scripts/coverage_baseline.py            # what has moved since the baseline
python3 scripts/coverage_baseline.py --update   # record where we are now
```

`coverage_baseline.txt` is committed: per file, hit/total for lines and functions, and the
signatures of the functions with no observations. Update it in the same commit as the change that
moved it, while the reason is still known.

It **reports and never gates**, it records counts rather than percentages, and it treats function
movement as the signal and line movement as weather. Each of those is a deliberate choice with a
measurement or an argument behind it — see **[Testing and Code Coverage](testing.md)**, which is
where the policy lives. This page covers only how to run it.

### Orphaned build directories are removed first

`remove_orphaned_target_directories()` runs before the capture, deleting any build-tree directory
whose source directory no longer exists. CMake mirrors the source layout into the build tree but
never tidies up after a rename, so `applications/binary_gateway/` left its target tree, its
`CMakeFiles/` and its `.gcno` files behind when it became `applications/binary_order_gateway/`.

That is harmless to an ordinary build and fatal to coverage, because **gcovr searches the whole
build tree before the report-level `--exclude` filters apply**. It finds the orphan's `.gcno`, no
`.gcda` beside it, cannot resolve the compilation directory the notes record, searches upward, and
aborts at `/` where it cannot write `.gcov` files. The symptom is hundreds of `Could not open
output file` lines naming standard-library headers, which point nowhere near the cause.

Note the asymmetry that makes the obvious alternative wrong: excluding `applications/` from the
*search* to match the report's excludes would discard real data, because the integration tests
execute the applications, so those objects carry genuine coverage of the library headers compiled
into them.

### What the rewrite corrects, and why

`rewrite_tracefile_for_genhtml()` in `build.py` makes three corrections. The first is a
compatibility fix; the other two exist because the raw report was actively misleading.

**Logging-macro function records are dropped.** Every `PUBSUB_LOG` call site emits an
`FMT_COMPILE_STRING` lambda that gcov records as a function and never marks executed -- 144 of
them when measured on 2026-07-26, every one uncovered, because they are uncoverable by
construction. They ruined the per-file function figures: `OutboundConnectionManager.cpp` read
40.5% while all 17 of its real member functions were being called, and `TimerHandler.cpp` read
25.0% with 3 of 3 called. The log *lines* were already excluded by
`--exclude-lines-by-pattern`; dropping the matching function records makes the two treatments
consistent. Nothing else is removed -- no real function, no line, no branch.

**Summary counters are recomputed from the records.** gcovr's `LF`/`LH`/`FNF`/`FNH` disagree with
its own per-line records for template-heavy headers: `ThreadWithJoinTimeout.hpp` claimed `LF:1145`
for a 196-line file whose records hold 64 lines. `genhtml` always recomputed from the records, so
the HTML was right, but anyone reading the tracefile directly got a figure roughly seven points
too low.

**gcovr's `--print-summary` is not used.** It counts each template instantiation as separate lines,
so it reports a larger denominator than the rendered report -- two different numbers for the same
thing. `build.py` prints the corrected totals instead, so what the build says matches what the
HTML shows.

### Cost, and run-to-run variation

A coverage build from scratch -- empty build directory, all C++ test suites, report generated --
took **226 seconds** on the development workstation (2026-07-26, `-j` default, `--no-java
--no-doxygen`). Budget four minutes rather than the one an incremental build takes, and note that a
300-second timeout is uncomfortably close to the measured figure.

The line total moves by a handful of lines between runs -- 5398, 5421, 5427 across three runs of
the same tree. That is expected: several integration tests are timing-dependent, so which branches
of a concurrent path get taken varies. Treat a change of a few lines as noise and look for tens
before concluding anything moved.

### Reading the report

Line and branch coverage are the trustworthy columns. Function coverage is now meaningful too, but
remember what it measures: a function counts as covered once it has been entered at all, so a file
can show 100% functions and 65% lines -- `OutboundConnectionManager.cpp` does exactly that. Its
untested parts are branches inside functions the tests already call (partial writes, connect
failure, retry), not whole behaviours nobody invokes. Those need integration tests against a real
peer socket, which is what `integration_tests/OutboundConnectionRetryIntegrationTest.cpp` and
`TlsOutboundIntegrationTest.cpp` already do.

---

## Holding the documentation to what the code does {#doc_claims}

The build runs three checks over `docs/`, and skipping them is `--no-docs-check`.

`check_docs.py` checks that links resolve and that no document is reachable from nothing.
`check_doc_claims.py` checks something links cannot: whether what a document *says about the
code* is still true. `check_wording.py` refuses words and phrases that readers have not understood, and says what to
write instead. They are listed in `scripts/wording_not_to_use.toml`, and a word is added there each time one is corrected. It does not
look at text marked as code, so a message quoted from a program's log is put in backquotes. It cannot find an unclear word that is not on the list.

`check_shared_memory_failures.py` refuses the [table of what can fail in shared memory](../framework/shared_memory_between_programs.md#shared_memory_conditions) if any combination of failures has no answer.

`check_doc_claims.py` exists because on 2026-08-31 five statements were found to be wrong, none of them by anyone
reading the documentation. One section was headed "Planned Migration to `fix_codec` (not yet
done)" five weeks after the migration landed. Another described a form as "not yet built" that
was built. Four documents required a startup order that each of them contradicted in the same
sentence. Every one read perfectly well, and link checking reported the tree consistent
throughout, because the links were fine --- it was the sentences that were wrong.

**Mark a claim you expect to rot** with a comment naming the fact that would prove it. It is an
HTML comment, so it renders as nothing on GitHub and through Doxygen alike:

```markdown
<!-- verify: present applications/fix_session/FixParser.cpp "fix_codec::FixMessageReader" -->
The gateway frames inbound messages with a zero-copy reader from `fix_codec`.
```

The forms are `present`, `absent` and `count` (a path, some literal text, and for `count` how
many times), and `exists` / `missing` (a path alone). Text is matched literally, not as a
regular expression: a claim in prose is about a thing with a name, and the name is what should
be written down.

**What it cannot do**, and is not meant to: find an unmarked claim that has gone stale. A
checker that tried to read prose would be wrong in both directions. What this gives you is a
way to bind a sentence to the fact behind it, so the build fails rather than a reader finding
out months later.

**Both scripts existed before either was run by anything.** That is how the faults above
survived: a checker nobody runs reports nothing, which reads exactly like a checker with
nothing to report.

---

## See Also

- [Why the project does not use Conan](why_not_conan.md)
- [CPU Pinning](../framework/cpu_pinning.md) -- `SCHED_FIFO`, `isolcpus`, and what a machine needs for
  low-latency measurement
- [Roadmap](../roadmap.md)
