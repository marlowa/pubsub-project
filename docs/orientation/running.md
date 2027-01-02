# Building, deploying and running

Everything needed to take a fresh clone to a running system on one machine: build it, package it,
deploy it, and start it.

For the build itself in depth — the flavours, why cleaning between them is unnecessary, and where
instrumented artefacts go — see [building](building.md). This page is the path through, not the
detail of each step.

> **One thing none of this can do for you.** The filesystem holding the sequencer's log must be
> mounted `lazytime`, or the venue stalls for hundreds of milliseconds at a time under load. See
> [filesystem requirements](../operations/filesystem_requirements.md).

## Developer Quick-start (`devsetup.sh`)

The fastest path from source to a running sandbox is the convenience wrapper, which builds, makes a release, stops any sandbox still running, and deploys, in that order. It then checks the deployed authentication service and FIX gateway on their own, each started from a configuration the check writes, with `scripts/auth_service_test.py` and `scripts/fix_capture_test.py`; `--no-tests` leaves that out, with the build's own tests:

```bash
./scripts/devsetup.sh                        # first time (creates DB)
./scripts/devsetup.sh --skip-create-db       # subsequent runs: DB exists, credentials exported again
./scripts/devsetup.sh --skip-db              # skip the database step entirely, credentials included
```

On a machine where creating the database would stop to ask for the `postgres` password, use
`--skip-db` once the database exists.

Once setup completes, start the stack:

```bash
python3 scripts/devenv.py start
```

`devsetup.sh` sets the required environment variables (third-party library paths and versions) and forwards all arguments to `devsetup.py`. Any flag accepted by the build or deploy steps can be passed through — see `./scripts/devsetup.sh --help`.

## Code formatting (clang-format)

C++ is formatted with `clang-format` per the root `.clang-format`. A pinned version is installed with the Python dev extras so every machine (dev and RHEL 8) formats identically, regardless of the OS-provided clang-format:

```bash
pip install -e python[dev]          # provides the pinned clang-format
scripts/install-git-hooks.sh        # enable the pre-commit hook (once per clone)
```

The pre-commit hook (`.githooks/pre-commit`) checks **only the lines each commit touches** via `git clang-format`, so the existing tree does not need to be fully reformatted first. If a staged change is not clean, the commit is blocked with the exact diff and this fix:

```bash
git clang-format --staged && git add -u
```

## Building (`build.py` / `build.sh`)

```bash
./scripts/build.sh
```

Builds both the C++ components and the Java admin service, runs all tests, and stages the result into `installed/` at the project root (`installed-rocky8/` on Rocky Linux 8 and `installed-rhel8/` on Red Hat Enterprise Linux 8, and a directory of its own for each instrumented build; see [building](building.md)). This staging directory is what `release.py` reads from. In the developer sandbox the deployed system also runs from it, because `dev.toml` sets `paths.install_dir` to the relative path `installed`, and on Rocky or Red Hat 8 the first directory of every relative path in the environment file's `[paths]` section is given the same suffix as the staging directory (`scripts/target_platform.py`). The two platforms can then share one project tree, as the Rocky 8 container does, without either writing over the other's binaries, configuration or logs. An absolute path, such as `/opt/pubsub` in `prod.toml`, is used as it is written.

Unit tests and integration tests run automatically. The build script reports signal-based failures (SIGABRT, SIGSEGV, etc.) by name.

Common options:

| Flag | Effect |
|---|---|
| `--no-java` | Skip the Java admin service build |
| `--no-cpp` | Skip the C++ build; build Java only |
| `--clean` | Clean before building (C++: deletes `build/`; Java: runs `mvn clean`) |
| `--no-tests` | Skip all tests (C++ unit/integration tests and Maven Surefire) |
| `--valgrind` | C++ build with Valgrind-compatible options (disables lock-free optimisations) |
| `--doxygen` | Generate Doxygen documentation after the C++ build |
| `-j N` | C++ build parallelism (default: 4) |
| `--no-include-check` | Do not run the include check described below |
| `--clang-tidy` | Run the full clang-tidy analysis instead of an ordinary build, in `build-clang-tidy-clang`; `scripts/clang_tidy_baseline.sh` runs it from a clean build directory and compares the result with `sca-results/` |

**The include check.** As each C++ file is compiled, the build runs clang-tidy on it with three checks, and stops on
anything any of them reports. `misc-include-cleaner` stops it if the file includes a header it does not use, or uses a
name without including the header that declares it. `bugprone-unchecked-optional-access` stops it if the file uses
the value of a `std::optional` without first making sure there is one, and `performance-enum-size` if it declares an
enum whose base type is larger than its values need. The project has none of either, and these two keep it so; they
also look at the project's own headers the file includes. The two cost about one second more on the largest file,
`SequencerThread.cpp`, whose check takes about ten. Only the files the build compiles again are checked: those changed, those including a
header that changed, and the few that include the generated `BuildInfo.hpp`, which changes on every build. Measured
on 24 December 2026 with 4 jobs, it adds about 15 seconds to a build after one changed `.cpp` file, about 35 seconds
after a change to a header that 22 files depend on, and about 2 minutes to a whole build. It needs clang-tidy 17 or
later; without one the build goes on without the check and says so. It is not run in the coverage,
AddressSanitizer or ThreadSanitizer builds, which compile the same files as the ordinary build.

An include that clang-tidy wrongly calls unused, because it credits the name the file uses to another header, is
kept by marking it `// IWYU pragma: keep`. A header that is not meant to be included directly, but which the check
would ask for, is listed in `IgnoreHeaders` in `CMakeLists.txt`.

The check's answer depends on the clang-tidy version and on the versions of the libraries whose headers it reads, so
a file can pass on one machine and fail on another. The code passes it in both places it is built: with clang-tidy 18,
OpenSSL 3 and the current GNU C library on Linux Mint, and with clang-tidy 22, OpenSSL 1.1.1 and GCC 8.5's standard
library in the Rocky 8 image. A change to includes should be built in both. In particular, a header that only
OpenSSL 3 has, such as `<openssl/types.h>`, must not be included, because the build on Red Hat 8 then fails.

`build.sh` is a thin wrapper that sets the platform-specific environment variables required by CMake and then calls `build.py`.

## Building on RHEL 8 with Docker

The `Dockerfile` at the project root provides a Rocky Linux 8 build environment that matches the RHEL 8 production target. Use it to verify RHEL 8 compatibility without access to a physical RHEL 8 machine.

### Step 1 — Install Docker (once, on your Mint machine)

```bash
sudo apt install docker.io
sudo usermod -aG docker $USER
```

Log out and back in after the `usermod` step so the group membership takes effect. Verify with:

```bash
docker run --rm hello-world
```

### Step 2 — Build the image (once, or when the Dockerfile changes)

From the project root:

```bash
docker build --network=host -t pubsub-rhel8 --build-context tla2tools=$THIRDPARTY_DIR/tla2tools-1.8.0 .
```

`--network=host` lets the steps that download packages use the machine's own network and name lookup. Without it, on some machines, `dnf` inside the build cannot look up the address of `mirrors.rockylinux.org`, and the build stops at the first step that installs a package, even though a container started with `docker run` can look it up.

This downloads Rocky Linux 8, installs the compiler toolchain and PostgreSQL, and saves the result as a local image called `pubsub-rhel8`. It takes a few minutes the first time; subsequent builds are fast because Docker caches layers.

`$THIRDPARTY_DIR` is the third-party directory on your machine, the one the host build uses. The image takes the TLA+ model checker, `tla2tools.jar`, from its `tla2tools-1.8.0/` directory instead of downloading it, and checks the file's SHA-256 checksum against the one in the `Dockerfile`. Release 1.8.0 of the TLA+ tools is a pre-release, which the TLA+ project rebuilds and uploads again under the same name, so a download would not match the build every model in this project has been checked with: the build of 30 October 2026. A different file stops the image build at the checksum. Without the `--build-context` argument the build stops at the line that copies the jar, because Docker then looks for an image named `tla2tools`.

The same directory must hold the Kafka 4.3.2 release unpacked as `kafka_2.13-4.3.2/`, and the Apicurio Registry 3.4.0 release unpacked as `apicurio-registry-3.4.0/`. The image does not contain them. It names them under `/development/3rdparty`, where the container mounts the directory, because the development environment runs the order activity recorder, and its deploy step and `devenv.py` start Kafka and the schema registry.

### Step 3 — Create the database volume (once, ever)

Docker containers are thrown away when they exit. A **named volume** gives the PostgreSQL data directory a permanent home on your host so the database survives across container runs:

```bash
docker volume create pubsub-pgdata
```

### Step 4 — Get a Rocky Linux shell

```bash
docker run -it --rm \
    --ulimit memlock=-1:-1 \
    -v "$(pwd)":/workspace \
    -v /path/to/thirdparty:/development/3rdparty \
    -v pubsub-pgdata:/var/lib/pgsql/data \
    pubsub-rhel8
```

You are now at a bash prompt inside Rocky Linux 8. The flags mean:

| Flag | Effect |
|---|---|
| `-it` | Interactive terminal — required for a usable shell |
| `--rm` | Delete the container automatically when you type `exit` |
| `--ulimit memlock=-1:-1` | Lets processes in the container lock any amount of memory, as a host that runs the venue must (see [the locked-memory requirement](../operations/locked_memory_requirement.md)). Docker's default is 8 MiB, too little for the matching engine and the sequencer to start, and for the unit test that locks a table of a million entries |
| `-v "$(pwd)":/workspace` | Mounts the project root into the container at `/workspace`; edits are shared instantly in both directions |
| `-v /path/to/thirdparty:/development/3rdparty` | Pre-built third-party libraries (fmt, quill, etc.) built for Rocky 8. This is the path the real RHEL8 build hosts use, and it must stay outside `/workspace`: CMake leaves directories inside the project tree out of the install RPATH, so a tree mounted under the project links but is not found at run time |
| `-v pubsub-pgdata:/var/lib/pgsql/data` | Persistent PostgreSQL data directory |

The container entrypoint initialises the PostgreSQL cluster (first run only) and starts the server before dropping you into the shell.

### Step 5 — Set up the database (first time inside the container)

```bash
./scripts/build-release-deploy.sh --no-java --no-pylint --sudo-postgres
```

`--sudo-postgres` causes `create_db.py` to run `psql` as the `postgres` Unix user, which is required for peer authentication. `--no-java` skips the Java build, which the image can do (it installs Java 21 and Maven) but which this step does not need.

### Step 6 — Subsequent runs

Start a new shell the same way as Step 4. The database already exists on the volume, so pass `--skip-db`:

```bash
./scripts/build-release-deploy.sh --no-java --no-pylint --skip-db
```

### Build and test only (no deploy, no database needed)

If you only want to compile and run the C++ tests, omit the database volume entirely:

```bash
docker run -it --rm \
    --ulimit memlock=-1:-1 \
    -v "$(pwd)":/workspace \
    -v /path/to/thirdparty:/development/3rdparty \
    pubsub-rhel8
```

Then inside the container:

```bash
./scripts/build.sh --no-java --no-pylint
```

### Notes

- **Pylint:** `--no-pylint` is recommended because the pylint version on Rocky 8 may differ from the development machine and produce false positives.
- **Ninja vs Make:** `build.sh` respects the `CMAKE_GENERATOR` environment variable. Add `-e CMAKE_GENERATOR=Ninja` to the `docker run` command if ninja is installed in the container.
- **Java builds:** the image installs Java 21 and Maven, so `admin-service` and `fix-test-client` can be built inside it by leaving out `--no-java`.

## Packaging (`release.py`)

Assembles a versioned deployment artefact from the build staging area:

```bash
python3 scripts/release.py
```

Reads the version from `project(... VERSION x.y.z ...)` in `CMakeLists.txt` and the git short hash from `git rev-parse`. Reads binaries and the admin-service JAR from `installed/` (`installed-rocky8/` on Rocky Linux 8, `installed-rhel8/` on Red Hat Enterprise Linux 8). Outputs `release/pubsub-<version>-<hash>.tar.gz` containing `bin/`, `lib/`, `etc/` (config templates with unexpanded `${placeholder}` values), `db/`, `environments/`, `devenv.py`, `deploy.py`, the operator's tools `operator_halt.py`, `trading_phase.py` and `trading_day.py`, the modules those scripts import (`operator_requests.py`, `cpu_layout.py`, `target_platform.py`, `toml_parser.py`, `certificates.py`, `environment_components.py`, `kafka_administration.py`, `development_kafka.py`, `development_servers.py`, `development_schema_registry.py` and `schema_registry.py`), `schemas/` (the schemas of what the venue publishes outside itself), and a `release.json` manifest.

A build for a platform other than the development host appends its tag, giving
`pubsub-<version>-<hash>-<mode>-rocky8.tar.gz`. A release tree is not portable between the two —
a gcc-8.5 build links against an older glibc and names its own third-party tree in the RPATH —
and the release directory is shared with the Rocky container, so both artefacts land side by
side and the name is the only thing telling them apart.

Options: `--install-dir` (staging directory, default: `installed`, or `installed-rocky8` on Rocky Linux 8 and `installed-rhel8` on Red Hat Enterprise Linux 8), `--env`, `--version`, `--output-dir` (default: `release`), `--no-git-hash`, `--mode` (`release` or `debug`, recorded in the artefact's name) and `--sanitizer` (`none`, `asan`, `tsan` or `valgrind`, likewise).

## Deployment (`deploy.py`)

Unpacks a release artefact and prepares it for launch:

```bash
python3 scripts/deploy.py --env environments/prod.toml \
                  --artefact pubsub-<version>-<hash>.tar.gz \
                  --install-dir /opt/pubsub \
                  --skip-certs
```

`prod.toml`, `preprod.toml` and `test-1.toml` are examples, with invented machine names: each says so at its top and
in its `[env]` section (`placeholder = true`), and `deploy.py` refuses them unless given `--placeholder-environment`.

### How the environment files are combined {#environment_files}

**`dev.toml` holds every setting, and another environment's file holds only what is different there.** The other
three say `starts_from = "dev.toml"`, and `scripts/environment_file.py` combines the two files for every script that reads an
environment. A setting added to `dev.toml` so reaches them by itself.

- A table changes only the settings it names. A list is replaced whole, and so are the `[machines]` tables.
- `leaves_out` names the programs and sections that only a development machine has, such as the FIX test client and its own Kafka.
- A setting that `dev.toml` does not have is refused, because it is probably a spelling mistake.
- `dev.toml` lists, in `[each_environment_gives_its_own]`, the settings whose development values must not be used anywhere else: addresses,
  passwords, certificates and directories. An environment that has not given its own is refused, and the refusal names the settings.
- `deploy.py` refuses an environment that puts programs on the wrong machines ([the layout](../availability/wal_and_ha.md#ha_machine_layout)).
- After a deployment, `environment_deployed.txt` in the installation lists every setting and the file it came from, without the passwords.

The tests combine these files on every build, fill in every program's configuration from the result, and check the layout.

### What `deploy.py` does

Steps performed in order:

1. **Unpack** the artefact into the install directory, stripping its top-level directory.
2. **Expand config templates** — substitutes `${placeholder}` values in all `etc/**/*.toml` files. Placeholder names are derived mechanically from the environment TOML by flattening every section and key into a single string: `[section] key` → `${section_key}`. For example, `[arbiter_primary] peer_host` in the env TOML becomes `${arbiter_primary_peer_host}` in the component template. A small number of placeholders are injected programmatically by `deploy.py` itself rather than read from the env TOML (currently `${paths_install_dir}`, `${shared_reactor_cpu_registry_shm_path}`, and `${shared_reactor_cpu_registry_lock_file}`). An undefined placeholder causes a hard exit naming the file and the missing key — there are no silent failures.

   **Tracing a placeholder:** if you see `${foo_bar_baz}` in an application template and cannot find its value, either (a) open the env TOML and look for a `[foo]` section with key `bar_baz`, or (b) search `deploy.py` for `namespace["foo_bar_baz"]`.
3. **Generate TLS certificates** — self-signed via `openssl req -x509` for each `[tls.*]` section, and, from `[operator_certificates]`, a certificate authority for operators, a certificate it signs for each sequencer's listener for operators, and an operator's certificate, which `operator_halt.py` presents to halt trading or lift a halt. Pass `--skip-certs` when placing CA-signed certificates for production.
4. **Create the database** — delegates to `db/create_db.py`.
5. **Export SCRAM credentials** — delegates to `db/export_credentials.py`.
6. **Set up Kafka and the schema registry** — only where the environment runs the order activity recorder (`enabled = true` in the `[oar]` section). Creates the topic the recorder publishes to if it is missing, refuses one whose settings could lose events or stop the recorder publishing, and gives the recorder permission to use it. It needs an unpacked Kafka release, whose directory the environment variable `PUBSUB_KAFKA_DIRECTORY` names, and Java 21. It then registers the schema of the recorder's events with the schema registry, saves an export of the registry, and writes the schema's number into the recorder's configuration. The development environment runs a Kafka and a schema registry of its own, so there both `deploy.py` and `devenv.py` need `PUBSUB_KAFKA_DIRECTORY`, `PUBSUB_APICURIO_DIRECTORY`, which names an unpacked Apicurio Registry release, Java 21 and Apache httpd. See sections 8.2 and 10.5 of [oar_external_stream.md](../pubsub/oar_external_stream.md#oar_external_stream). The development environment runs the recorder. `devsetup.sh` names Kafka 4.3.1 in `kafka_2.13-4.3.2` and Apicurio Registry 3.4.0 in `apicurio-registry-3.4.0`, both in the third-party directory, unless the shell already sets the two variables, and writes both into `tmp/cmake_env.sh`. Load that file with `. tmp/cmake_env.sh` before running `devenv.py` or `deploy.py` by hand. The Rocky 8 image sets both variables to the same directories under `/development/3rdparty`.

The install directory defaults to `paths.install_dir` from the env TOML (`installed/` for dev, `/opt/pubsub` for prod).

Options: `--skip-certs`, `--force-certs`, `--skip-db`, `--skip-create-db`, `--drop-db`, `--sudo-postgres`, `--liquibase-contexts`.

## Developer Sandbox (`devenv.py`)

`devenv.py` starts, stops, and monitors the full component stack on a developer machine. It reads component definitions and paths from an environment TOML (default: `environments/dev.toml`).

**Prerequisite:** run `devsetup.sh` (or its build, release and deploy steps by hand) before the first start.

**Starting everything:**

```bash
python3 scripts/devenv.py start
```

Components are started in the order defined in `[startup_order]` in the env TOML, with a 1-second delay between each. Each component's application log is `installed/log/<name>.<trading day>.log`, such as `sequencer_primary.20261116.log`. The Java components are web programs, which write everything to that log and nothing to their console. For a C++ component it is the Quill log, and what it writes to its standard output and standard error is captured in `installed/log/<name>.<trading day>.stdout`. The trading day is in the name so that two days never share a file. PID files go to `<run_dir>/<name>.pid`, where `run_dir` is set in the `[paths]` section of the env TOML (`installed/run` in `dev.toml`).

**Checking status:**

```bash
python3 scripts/devenv.py status
```

**Stopping everything:**

```bash
python3 scripts/devenv.py stop
```

Components are stopped in reverse startup order. Stale PID files are cleaned up automatically.

**Finding a component's process.** Each program names the thread that runs its reactor, and that
thread is the program's main thread, whose name Linux shows as the name of the whole process. So
`top`, `ps`, `pidof` and `pkill` show and match these names, not the program's:

| Program | Name of the process and of its reactor thread |
|---|---|
| `arbiter` | `arbReactor` |
| `authentication_service` | `authReactor` |
| `binary_order_gateway` | `binGwReactor` |
| `fix_order_gateway` | `fixGwReactor` |
| `matching_engine` | `meReactor` |
| `matching_engine_publisher` | `mepReactor` |
| `sequencer` | `seqReactor` |
| `witness` | `witnessReactor` |

The names are abbreviated because Linux keeps at most 15 characters of a thread's name. To find a
process by the program it runs, match its command line, which also tells the primary from the
secondary: `pgrep -f sequencer_primary`, or `pkill -f` with the same argument.

**Restarting a single component** (useful during development iteration):

```bash
python3 scripts/devenv.py restart sequencer
python3 scripts/devenv.py restart               # restarts everything
```

**Skipping HA components** (run without arbiters, witness, and secondary instances), which it
refuses unless `[ha] enabled` is already false in the environment file:

```bash
python3 scripts/devenv.py --no-ha start
```

**Using a different environment:**

```bash
python3 scripts/devenv.py --env environments/test-1.toml start
```

**Options summary:**

| Flag | Default | Effect |
|---|---|---|
| `--env PATH` | `environments/dev.toml` | Environment TOML to use |
| `--no-ha` | off | Skip components with `ha_only = true`; refused unless `[ha] enabled` is false |
| `--delay SECONDS` | `1.0` | Pause between component starts |
| `--debug` | off | Set every C++ component's application log level to debug before starting |
| `--supervised` | off | Start each component under `scripts/launch.py`, which restarts it if it dies ([process death](../availability/process_death.md)) |
| `--fresh-book` | off | Delete the matching engines' open-order regions first, and any region set aside as `.unusable`, so the venue starts holding no orders; the write-ahead log is left alone |
| `--fresh-wal` | off | Delete the write-ahead logs first; never implied by `--fresh-book`. Where the environment runs the order activity recorder, its topic is emptied too |
| `--no-prometheus` | off | Skip components marked `metrics_only = true`, the Prometheus scraper |
| `--db-port PORT` | from `[db]` | The PostgreSQL port, as for `deploy.py` |

### Optional: netfilter on loopback

Every component runs on one machine in a developer sandbox, so all of the venue's traffic
crosses `lo`. Netfilter hooks fire on every packet regardless of interface, loopback included,
and about 13% of the CPU in both the gateway and the matching engine profiles is `nftables`
and `conntrack` as a result -- `nft_do_chain`, `nft_counter_eval` and `nft_immediate_eval` sit
near the top of both.

None of it is the venue's doing, and none of it exists in a real deployment, where the
instances sit on separate machines and the traffic goes over a network card. It is worth
removing only when the profile itself is what you are looking at, so that two runs compare:

```bash
sudo nft flush ruleset          # removes the overhead for this boot
```

**Do not do this on a deployed host.** The ruleset is there deliberately, and flushing it for
the benefit of a benchmark is a change to that host's firewall. A run made without flushing is
a valid run; it simply carries a known overhead that production does not.

See [Trading-day load](../operations/trading_day_load.md) for the measurements.

---

Back to [orientation](../orientation/README.md), or the [documentation contents](../README.md).

## Starting and ending a trading day (`trading_day.py`)

`devenv.py start` is for development runs. A trading day is started and ended by `scripts/trading_day.py`, which carries
out the procedures in [Starting and ending the trading day](../venue/start_and_end_of_day.md). It reads the
environment file as `devenv.py` does, and uses the same functions to start and stop the components.

```bash
python3 scripts/trading_day.py --operator alice start --trading-day 20261116 --schedule environments/schedules/trading_schedule.toml
python3 scripts/trading_day.py --operator alice end
```

`start` refuses while any process of the installation is running, or while any file of another trading day that a
component reads when it starts is present: the WALs and the files beside them, the open-order regions, the epoch files,
the lease promise records and the arbiters' statements. It names each file it found. When none is present it writes the run manifest, `installed/var/run_manifest.toml`, exports the
members' credentials and checks them, starts every component with `--trading-day`, and asks for the start of day with the
schedule. Run again on the same day, once the manifest says the day's inputs are complete, it restarts the venue on the
day's files. The other files of a day cannot be taken for the new day's, so they do not stop it: a Quill log or captured
output has its day in its name, the credentials file is exported again before any component starts, and a FIX capture
file is emptied as its gateway starts. A Quill log or captured output without a trading day in its name is one a test
harness wrote, and is neither checked nor archived.

`end` asks the leading sequencer for the trading state, with a question that writes nothing, and refuses unless the venue
is in the end-of-day end of the day the manifest names, which the leading sequencer writes by itself once every copy of
the WAL is complete. Given `--operator-says-the-day-ended`, it asks nothing and takes the operator's word, which the
listing records; that is for archiving the files of a component that missed the end of day. It works only where every component runs on one machine, as here;
section 4 of [Starting and ending the trading day](../venue/start_and_end_of_day.md) describes the design that
replaces it, in which every component shuts itself down at the end of the day and its launcher archives its files. After that check, `end` stops every component, checks each has exited, and moves
every file of the day, including the Quill logs and captured output named with that day, into
`<archive_dir>/<trading day>/<machine>/`, with `listing.txt` giving each file's size and
SHA-256 checksum. `archive_dir` is set in the `[paths]` section of the environment file (`installed/archive` in
`dev.toml`). A file outside the installation, such as a WAL on another disk, is archived below
`outside_the_installation/` at its whole path.

After a test harness has run, `devenv.py start --fresh-wal --fresh-book` clears the WALs, regions and records it left,
so that `trading_day.py start` finds none of them.
