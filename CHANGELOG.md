# Changelog

All notable changes to this project are documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).
While the major version is `0`, the public API is not yet considered stable and may
change in any release.

## [Unreleased]

### Changed

- **The switch for high availability is `enabled` in the section `[ha]` of every component's file.** The sequencer and the matching
  engine publisher called it `ha_enabled`, and the order gateways had it as `ha_enabled` in `[sequencer]`. A component given
  a file with the old name refuses to start (BUG-0386).
- **More wrong configurations are refused at start-up.** The administration service refuses a properties file that leaves out any
  setting, naming it, where it used to use a value written in its code (BUG-0384). The sequencer and the matching engine
  publisher refuse a WAL segment too small for the largest record (BUG-0389).
- **Every C++ component refuses to start when its file holds a setting that nothing reads**, such as a misspelt one, and names
  the file and each such setting. A setting that has no effect because a feature is switched off is accepted, and the component
  logs that it is not used, with the reason. The drop copy gateway's files lose `mode`, `max_file_size` and `max_backup_files`
  from `[logging]`, which it never read: take them out of any file of your own (BUG-0385).
- **The FIX gateway answers a message of a type it does not support**, such as an amend, with a BusinessMessageReject saying so,
  where it used to send nothing (BUG-0344).
- **A Debug build has directories of its own**, `build-debug/` and `installed-debug/`, and no longer replaces the release programs in
  `installed/` (BUG-0321).
- **`fix_load_client.py` never reuses a ClOrdID by default, and its result is REFUSED when the venue refused any order** (BUG-0330).
- **The arbiters, the witness, the authentication services and the matching engine publishers serve their measurements whether or
  not they are pinned to processors** (BUG-0387).
- **`leader_follower.dsl` is now `venue_messages.dsl`.** It holds the messages the venue's components send one another, most
  of which have nothing to do with which instance leads. The generated C++ header and Python module, and the admin service's
  Java class, `VenueMessages`, are renamed with it.

### Removed

- **The matching engine publisher's setting `default_max_lag_records`**, and its section `[subscriber_lag]`. It claimed a limit on
  how far a subscriber may fall behind, and nothing used it: no subscriber is ever dropped for being behind (BUG-0334, BUG-0388).
- **The messages `StatusQuery` and `StatusResponse`**, which no component sent.
- **The halt a matching engine asked for when it could not account for the orders the venue holds.** The WAL is never
  trimmed, so an engine rebuilding its book from the WAL always reaches the first command of the day, and the halt
  could never be asked for. The `HaltRequest` message, the sequencer's handling of it and the reason
  `CannotAccountForBook` are removed, and the phase of the trading day now moves on during any halt (R-0169). An engine
  sent a WAL that starts after the first command of the day says at Critical that the sequencer has lost records of the
  day, and stops with a failure status (R-0123; BUG-0209, dismissed).
- **The Warning, every 30 seconds once the WAL held 5 million records, that nothing was reclaiming it.** The WAL is
  never trimmed, so it described the venue working as designed. The Warning below replaces it (BUG-0048).

### Added

- **A binary member is told when a report may be one it has been sent before.** The gateway sends such a report inside a new
  message, `PossibleRepeat` (id 706 in `binary_session.dsl`), and every other report as before. A member's program must handle the
  new message, or it will not see those reports (BUG-0392). `binary_client` prints `PossibleRepeat=yes` or `no` for each report.
  Scenario 181 checks this.
- **A binary member is sent every report that did not reach it, including those lost on the way when its connection broke.** Its
  Logon has two new required fields, `last_report_received` and `last_report_trading_day`, and the venue sends every
  report for its session after that one (BUG-0046). `binary_client` and `binary_load_client` keep the number in a file with
  `--last-report-directory`; without it they are sent every report of the day for their comp id at each logon.
  Scenarios 177 to 179 check this.
- **A member is sent the reports it missed, and the messages it asks to be sent again, only as fast as it reads them.** The
  sequencer sends the next batch from its WAL once the member's connection has taken the last (`MemberBatchEnd`,
  `MemberBatchTaken`), and works on several members' requests in turn. A slow member returning after a long absence is no
  longer disconnected part way through its reports, and delays no other member (BUG-0379).
- **A returning member goes from its missed reports to live ones without losing or reordering any.** It is sent nothing live
  until it has caught up from the WAL. If the leading sequencer dies part way through, its gateway asks the new leader to carry on
  after the last report the member was sent (BUG-0393). New reports are never dropped because the room to hold them is full
  (BUG-0394). A member that trades while it is behind does not bring its gateway to the limit on unanswered commands.
  Scenarios 169, 170 and 171 check these.
- **A member that falls behind while it trades is no longer disconnected for being slow.** When more than
  `[members] reports_waiting_maximum` reports may be waiting for its connection, its gateway stops passing on new ones, and
  has them sent from the WAL as the member reads (BUG-0379). The setting is required in both order gateways, and is
  32,768 in the shipped files. Scenarios 172 to 175 check this.
- **A FIX member that asks for messages again is sent the right ones while it has reports still to come.** The sequencer counted
  back from the member's newest report in the WAL, although its gateway had yet to send that one, and so sent later reports than
  those asked for (BUG-0397). It now counts back from the last report the gateway has sent.
- **A member that stops reading altogether is disconnected.** An order gateway closes a member's connection that has taken nothing
  for `[members] taking_nothing_disconnect_seconds` while more waits to be sent to it (BUG-0379). The setting is required in both
  order gateways, and is 30 in the shipped files. A member that is slow but still reading is never closed for it. One that is
  closed can log on again and is sent the rest. Scenario 176 checks this.
- **A Warning when the disk holding a sequencer's WAL is running short.** Each sequencer instance compares the free
  space on its WAL's disk with what the rest of the trading day needs: the commands the venue can still take today, each
  costed at what each command so far has added to the WAL. It logs a Warning when the space is short, and an Info line
  if room is made. A test shows that an append the disk cannot hold throws and leaves every earlier record whole.
- **A check at start-up that the disk holding a sequencer's WAL has room for the busiest day configured.** The
  sequencer compares the free space with the commands the record of command identifiers is reserved for, at the new
  required setting `wal.bytes_for_each_command` (833 bytes, measured), less what the WAL already holds, and logs the
  answer, at Warning when the space is short. It starts either way (BUG-0048).
- **An `asan` stage in the release check.** It builds with AddressSanitizer and runs every unit and application test
  program in that build; a program that reads or writes memory it does not own, or ends with memory it never freed,
  fails it (BUG-0362).

### Fixed

- The reactor threads, which carry every order, no longer use the heap: not in their housekeeping, nor for each message that arrives on a
  connection to a service whose name is longer than 15 characters. The sequencer's thread does not use it to set timer events aside.
  `heap_allocation_count.py` checks the reactor threads too (BUG-0363).
- The Java decoders refuse a message whose list count or length it could not hold, where they threw an exception or tried to make an
  array of that size (BUG-0328).
- The sequencer no longer reads the empty rest of a WAL segment when it looks for the answer to a command sent again, which took about
  4 ms (BUG-0354).
- No Warning is written when a member's connection closes while its last bytes are being handled (BUG-0364).
- **A slow disk no longer holds up the threads that handle orders when the trading phase changes.** The matching engine, the
  sequencer, the order gateways and the matching engine publisher have a thread of their own write their last-state files, and wait
  for it only before stopping for the end of the day. A write that fails during the day is logged as an Error and no longer stops
  the component (BUG-0399). Scenario 180 checks this.
- **After a change of sequencer leader at a busy time, members are no longer sent again nearly every report they already
  had.** The new leader repeats only those of about the last 100 milliseconds, as intended (BUG-0395).
- **A gateway that asks again for a member's reports, while an earlier request is still being answered, no longer mixes the
  two answers.** The member could lose some reports and be sent others twice (BUG-0396).
- **A comp id has one session at a time on a gateway.** The FIX gateway let a comp id log on again on another connection
  while its earlier session was open, and then sent what the venue said for that comp id to whichever session it found
  first: a new session could wait five seconds for numbering the gateway had given to the old one. It now refuses such a
  Logon with a Logout saying the comp id is already logged on, as the binary gateway does; the binary gateway now also
  refuses a second logon while the first is still being authenticated. Scenario 165 checks both (R-0249; BUG-0365).

- **A matching engine started again sends the reports that had not reached the WAL when it was killed.** The engine keeps
  each report it sends in a file beside its open-order region, and on starting again sends those the WAL lacks, marked as
  possible repeats. Without this a member was never told that such an order was on the book. The new setting
  `[order_book] reports_kept_bytes`, the size of that file, is required in every matching engine configuration.
  Scenario 167 checks it (BUG-0378).
- **A member of the binary gateway is sent the reports produced while it had no connection.** As a FIX member already
  was: the binary gateway tells the sequencers the last report it sent each member, and asks for the rest when the member
  logs on again (R-0005). The sequencer also now writes a member's protocol into the WAL with each of its reports,
  connected or not; without it, the reports produced while a binary member was away were read back as a FIX member's.
  `binary_client --stay-seconds` prints what it is sent while it waits. Scenario 166 checks it (BUG-0391).
- **An object sent to another thread is freed if its message is never delivered.** The sequencer's WAL reading thread
  and the order activity recorder send objects to another thread in messages that point at them. A message dropped on
  the way, because its thread had stopped or was stopping, lost the object, and the AddressSanitizer build reported the
  leak. Every place a message can be dropped now frees what it carries (BUG-0390).

## [0.8.0] - 2026-12-27

This release adds two components: the drop copy gateway, which sends members' risk systems a copy of their execution
reports, and the order activity recorder, which publishes what happens to every order to Kafka. Forty-five entries of the
bug list were closed or dismissed in this release, and the list now holds 388 entries.
72 bugs are open, 4 of them high severity. `docs/releases/v0.8.0.md` gives the highlights and what to change when upgrading.

### Added

- **The drop copy gateway**, `applications/drop_copy_gateway`, runs as two instances, a and b, as the order gateways do.
  A drop copy client logs on over FIX with a comp id that may log on to no order gateway, and is sent a copy of the
  execution reports of the firms and comp ids its session is configured for, read from the matching engine
  publishers' topic of execution reports. A session that falls too far behind is reported, and a client logged on at
  the end of the trading day is sent a Logout before both gateways stop (BUG-0316, BUG-0341). The FIX session code it
  shares with the FIX order gateway is in a library of its own (BUG-0315). The Java test client can log on to either
  instance. Scenarios 140 to 144, 146 and 163 check it.
- **The order activity recorder**, `applications/order_activity_recorder`, makes an event of each execution report,
  written in Avro, and publishes it to Kafka through the new external messaging library,
  `libraries/external_messaging`. Two instances run, of which the leader publishes; a leader that cannot reach Kafka
  gives way to one that can. The venue never halts because the recorder cannot publish. The leading matching engine
  publisher reports at Critical when the recorder falls behind, and the end of the trading day waits a limited time for
  the recorder and never longer. A day that has ended can be published again with `scripts/trading_day.py replay`, to a
  recovery topic of its own. The deployment sets up Kafka's topics and the schema registry, Apicurio, and the recorder
  logs in to Kafka with a password, a client certificate or, in a build that has it, Kerberos. The order event checker, a
  Java program, follows each order from the venue to a consumer, and a web page on port 8083 shows the orders
  published (`docs/pubsub/oar_external_stream.md`). Scenarios 150 to 162 check it.
- **The book has a configuration chapter**, which gives every setting each C++ component reads, what values it accepts,
  and the environment file and trading schedule they come from.
- **The release check runs every test program under ThreadSanitizer**, and a release check that passes every stage
  writes a record for its commit; `scripts/release_notes_for_github.py` writes a release's text only for a commit with
  such a record (BUG-0368).
- **The release check compares the full clang-tidy analysis with the committed baseline**, and fails if any file has
  a warning the baseline does not give it.
- **The Kafka producer, its clients and its report thread are tested against librdkafka's own Kafka cluster**, run
  inside the test.
- librdkafka 2.15.1 and Avro C++ 1.12.2 are third-party libraries of the build, named by `RDKAFKA_VERSION` and
  `AVRO_CPP_VERSION`.

### Changed

- **Every setting a component reads must be in its file**, and a component whose file leaves one out does not start.
  The few exceptions are listed in the configuration chapter, and `scripts/check_standards.py` refuses code that reads
  a setting as optional (BUG-0370). A credential now always carries its cancel-on-disconnect setting, its throttle
  limits and its gateway types, and the administration service sends them with each new password.
- **The write-ahead log is never trimmed**: it is kept whole for its trading day, and the disk is sized for it
  (R-0248).
- **A WAL record's checksum is computed a word at a time**, and a record larger than 512 bytes is no longer copied
  through a buffer from the heap (BUG-0357, BUG-0323). `ha_test.py` checks the checksums with the library's own code
  (BUG-0358).
- **A subscriber that has caught up is sent a new record in microseconds, not milliseconds**, and a subscription to a
  topic with few records no longer reads the whole WAL in one go (BUG-0348, BUG-0350, BUG-0351).
- **A timer start and cancel no longer create and destroy a timer** (BUG-0128), and a timer whose handler is slower
  than its interval no longer runs the handler once for every ring it missed, back to back (BUG-0360).
- **While the leader trades alone it syncs the WAL to disk at a set interval**, one second in the shipped files, so a
  power failure on its machine loses at most about that much (BUG-0135). The follower sequencer keeps up with its leader under overload (BUG-0264).
- **The FIX gateway behaves as a FIX session should**: it sends heartbeats and test requests to a member that goes
  quiet, confirms a logon that resets both sides' numbering, and keeps numbers a resend still needs (BUG-0317 to
  BUG-0319); scenario 145 checks a quiet session. It refuses text that is not valid UTF-8, a cancel whose Symbol or OrderQty is too long (BUG-0335), and an
  order with too many repeating-group entries (BUG-0324), and sends every field an execution report has (BUG-0340).
- **A request to cancel must name the order's own Symbol and Side** (BUG-0336), and a cancel that fails inside the
  matching engine leaves the order shown as open (BUG-0337). The matching engine's report accepting an order carries
  every field of the order (BUG-0339, R-0237).
- **What each part of the venue does with a message it cannot decode is decided and built**, so a malformed message
  from one member cannot stop the venue (BUG-0326, BUG-0327).
- **Logons are matched to their exchanges**, so two gateways logging members on at once no longer cause a genuine
  member to be refused (BUG-0203, BUG-0359). The administration and authentication services check each other's
  certificates (BUG-0343), and the library's outgoing TLS connections check that a certificate names the server
  (BUG-0342).
- **clang-tidy runs through CMake on each file as it is built**, every file includes each header it uses, on Mint and
  in the Rocky 8 image, and the warnings fell from 50 categories to 17 (BUG-0305).
- **Names in the code are written out in full**, and `-Wshadow` is an error.

### Fixed

- A matching engine asking to lead while still catching up could never finish (BUG-0287), and a standby engine whose
  connection was closed while it cancelled many orders stopped following the WAL (BUG-0349).
- A member could fill the sequencer's record of commands with cancels that each named the one before (BUG-0338).
- `LockFreeMessageQueue` never destroyed the object a message was moved out of (BUG-0382), and a component could
  return from `main` past a thread it had abandoned (BUG-0380).
- Doxygen stopped on the include graph of `Reactor.cpp` (BUG-0369), and the ThreadSanitizer build had not compiled
  since November (BUG-0368).

## [0.7.0] - 2026-12-06

New features are still frozen while the design is restored under `docs/history/recovery_plan.md`, and phase 12, returning
to the bug list, is under way. Forty entries were closed in this release and twenty-seven recorded, which leaves 39
open. The record of commands was rebuilt because the bug list needed it: once it was full, the venue stopped
trading. `docs/releases/v0.7.0.md` gives the highlights and what to change when upgrading.

### Added

- **The venue notices a matching engine that stays connected and stops working.** The leading sequencer asks each
  engine its position once a second. If the engine that orders are routed to has commands it has not applied, or
  reports it has not sent, and makes no progress for `engine_stall_limit_seconds` (3 seconds), the sequencer stops
  sending it orders and states that it may not lead, so that the other engine takes the lead. The judgement is made
  in `StalledEngineRule`, and the statement is part of the TLA+ model `MajorityLeaseHA.tla`. An engine that has led
  and is then barred exits with status 1, so its launcher starts a new process. Only a new process may lead again,
  and only once the other engine leads (`docs/availability/a_matching_engine_that_stops_working.md`; BUG-0194,
  BUG-0297). Scenarios 120 to 124 check it.
- **Each firm has a share of the day's new orders, so no member can bring about a halt.** The sequencer's setting
  `most_new_orders_in_a_day` is the venue's daily capacity for new orders, and the record of commands holds an entry
  for each new order and for its first cancel. Each firm's share is held in the database, exported for the leading
  sequencer, and written into the WAL at the start of the day. The leading sequencer refuses a firm's new orders
  beyond its share. An operator can change a firm's share for the current day with `scripts/operator_firm_share.py`
  or on the administration service's firm page, and every change is recorded. When the record is nearly full,
  trading halts, and that halt cannot be lifted the same day. A second cancel of an order is refused as every other
  refusal by the sequencer is, and a full record never searches the WAL
  (`docs/availability/the_record_of_commands_never_stops_trading.md`; BUG-0293). Scenarios 135 to 139 check it.
- **A member's reports for a resend are read from the WAL on a thread of their own**, not on the thread that
  sequences orders, so a resend reaching far back holds up no other member's orders (BUG-0113, first step;
  BUG-0006). A member is sent its reports in the order the WAL holds them, across all its orders (BUG-0292).
  Scenarios 131, 132 and 134 check it.
- **The FIX gateway acts on a member's SequenceReset**, both a gap fill and a reset, so a member that answers a resend
  request with a gap fill is no longer logged out (BUG-0308).
- **The FIX gateway publishes how many members are stuck on a gap in their numbering, and since when** (BUG-0058).
- **The administration service's desktop shows the venue's trading phase** (BUG-0266), and the Java test client
  shows the trading-session state the venue tells its member (BUG-0265).
- **A FIX member session client of the project's own,** `python/tools/fix_file_client/fix_session_client.py`. It
  keeps its sequence numbers between runs, answers a resend request, and has at most 10,000 orders unanswered at
  once. `ha_test.py` drives it for every FIX session, so fix8 is no longer needed to run the scenarios (BUG-0223).
  The FIX file client in the same directory sends FIX messages read from a file. `perf_run.py` and
  `callgrind_run.py` send their FIX load with it, and `perf_run.py` reports whether the FIX gateway stopped reading
  its members at its limit.
- **Every C++, Java and Python source file starts with the copyright and licence lines**, and the build checks it.
- **The build runs pylint over all the Python in the project with every check on.** Each exception is listed with
  its reason in `scripts/pylint_exceptions.toml`, and that list may only shrink (BUG-0014). The build also checks
  the bug list, and refuses a file or directory name containing white space.
- The round-trip and order-path histograms have boundaries from 250 microseconds to 2.5 milliseconds, where the
  tail falls under heavy load. Each program names the thread that runs its reactor.

### Changed

- **The record of commands is sized by new orders.** The sequencer's `identifiers_reserved` is replaced by
  `most_new_orders_in_a_day` and `default_firm_new_orders_in_a_day`, and the record is reserved for twice the
  first. The development environment's record holds 30 million new orders, enough for its own trading-day latency
  profile, and `perf_run.py` refuses a profile that does not fit (BUG-0294).
- **No thread that handles orders allocates from the heap.** The leading sequencer no longer allocates for each
  order or copies the reports that wait for the follower (BUG-0131); each lease request is held in fixed-size
  storage (BUG-0272); a matching engine holds its reports without allocating (BUG-0273); and the sequencer takes no
  WAL snapshot, which it used to write on the thread that handles orders (BUG-0286).
- **No queue grows during the day**, as measured in the four heaviest scenarios (BUG-0127).
- **A change of phase or a halt is told to the gateways only once the follower sequencer holds it** (BUG-0249).
- **A promise of a vote is recorded two seconds beyond its true expiry, not ten**, so an engine restarted moments
  before the leading engine dies takes the lead within the time orders are held for (BUG-0284).
- **A full store of unanswered commands is reported once when refusals begin and once when they end**, not once
  for every command refused (BUG-0259).
- The Rocky 8 image runs Python 3.12, as the Red Hat 8 host does, with pylint 4.0.5. The four code generators move
  to `python/tools/code_generators`. `scripts/build-release-deploy.py`, `sca-diff.py` and `sca-summary.py` are
  renamed `build_release_deploy.py`, `sca_diff.py` and `sca_summary.py`.
- The coding rules state that the C++ is C++17, and which C++20 features are not to be used.

### Removed

- **The sequencer's WAL snapshot** (BUG-0286). Its setting `snapshot_interval_seconds`, in the `[wal]` section, is
  replaced by `check_interval_seconds`, which says how often the sequencer publishes the WAL's gauge and warns if the
  WAL has grown large.
- **Halting one instrument** is no longer an entry of its own: it is part of BUG-0242, the venue's list of
  instruments (BUG-0065 closed).

### Fixed

- **A matching engine barred after leading could take the lead back two seconds later, before the other engine
  asked for it** (BUG-0297).
- **A leading sequencer whose lease had run out by its own clock went on acting as leader** until it had worked
  through its backlog (BUG-0262).
- **The FIX gateway counted no Logon when the sequencer was slow to report a session's numbering**, and took the
  member's first order for a gap (BUG-0298).
- **A FIX member's clean Logout never reached the sequencers**, so its resting orders were not cancelled (BUG-0289).
- **During a resend the FIX gateway sent the sequencer's refusals at once**, taking numbers the resend still needed
  (BUG-0290).
- **A gateway's limit on unanswered commands did not bound the commands waiting to be sent** (BUG-0279).
- **When the follower sequencer's report connection reached the FIX gateway**, every unanswered command was sent
  again and each member was sent a second report for each (BUG-0303).
- **A cancelled timer's descriptor was closed twice**, and could close another thread's file (BUG-0295).
- **An exception that ended an application thread stopped the process with exit status 0** (BUG-0278).
- **Reports for a session connected nowhere** all went to the FIX gateway's first instance, or were held until a
  flood of them was dropped (BUG-0258, BUG-0288). While the leader stopped waiting for its follower, it sent reports
  whose records were not yet committed (BUG-0285).
- **A TLS server that requires client certificates refused a client resuming its session.**
- **The tools:** the check that runs the matching engines on a copy of the WAL could write new commands into that
  copy (BUG-0261); `sca.py` reported finishing while threads were still writing (BUG-0300); the standalone test
  scripts are run by the build (BUG-0299); `binary_load_client --help` no longer connects to the venue (BUG-0253);
  `callgrind_run.py` runs again (BUG-0304); and the code that three scripts each held a copy of is shared (BUG-0302).

### Known limitations

- **39 bugs are open, 1 of them high severity**: the specification states behaviour that almost nothing tests
  (BUG-0068). `docs/bug_list.md` lists them.
- Under overload the follower sequencer still falls behind its leader (BUG-0264), and the WAL is not reclaimed during
  the day (BUG-0048, BUG-0113).
- The FIX gateway ignores a member's SequenceReset that would move its numbering back, instead of answering it with
  a Reject (BUG-0309).
- There is no compatibility on the wire between 0.6.0 and 0.7.0 components.

## [0.6.0] - 2026-11-21

New features are frozen while the design is restored, phase by phase, under `docs/history/recovery_plan.md`. Phases 1 to 11
of that plan are finished, and phase 12, returning to the bug list, is under way. The trading day was built during
phase 12, because the bug list needed it: a venue whose open orders were never cancelled at the end of the day, and
whose files from one day were taken as a restart on the next, broke two of the design principles. The entries below
describe the venue as it now is. `docs/releases/v0.6.0.md` gives the highlights and what to change when
upgrading.

### Added

- **The trading day.** Every phase is entered in order, once, either on an operator's request
  (`scripts/trading_phase.py`) or at the time in the day's schedule, which the leading sequencer holds and follows.
  Members' new orders and cancels are accepted only in pre-open and open; the gateways refuse them in every other
  phase and say why, and every member is told of each change of phase. The close cancels every order still open and
  tells each member. Every technical event is published on a topic of its own, `technical_events`.
  `docs/venue/trading_phases.md` and `docs/venue/start_and_end_of_day.md` describe it, and requirements R-0164 to
  R-0175 in the functional specification state it.
- **The start and the end of the trading day.** `scripts/trading_day.py start` checks the day's files, writes the run
  manifest and starts the day. Each component is given the trading day on its command line, `--trading-day D`, and
  refuses a file written on another day. The end of day is two events in the WAL: the end-of-day begin ends trading,
  and the leading sequencer writes the end-of-day end once the follower sequencer and both publishers hold every
  record up to the begin, or once a limit of time has passed. On the end every component shuts itself down, keeping a
  file of its last trading state, and its launcher archives its files under `archive_dir`.
  `trading_day.py end` archives the files of a component that missed the end. `scripts/trading_day_test.py` and
  scenarios 111, 113, 117 and 118 check it.
- **An operator halts trading, and lifts a halt, with `scripts/operator_halt.py`**, which the release ships with the
  two Python modules it needs (`lib/python/pdu_framing.py` and `leader_follower.py`). It sends
  `OperatorHaltRequest` to both sequencers over a listener for operators, `[operator]` in each sequencer's
  configuration, which accepts only TLS with a client certificate signed by the operator's certificate authority. The
  leading sequencer halts without cancelling anything, and lifts a halt only once a matching engine leads and every
  order and cancel written before the halt has been answered; otherwise it declines and says why
  (`docs/availability/voided_commands.md`, section 6). Scenarios 94 and 95 check it.
- **A gateway bounds what it has read and not yet answered.** Each gateway limits the commands it has sent and not
  yet had answered, a member connection to the binary gateway may have at most `messages_waiting_each` messages
  waiting, and each gateway instance accepts at most `[members] most_connected` members, refusing a logon beyond it with a
  reason. Its command queue is sized from those settings, so under overload the leading sequencer no longer falls so
  far behind that it loses its lease (BUG-0251, BUG-0279).
- **The matching engine paces its reports.** While the leading sequencer has a set number of its reports waiting, the
  engine stops reading commands, so a fast catch-up no longer loses reports (BUG-0234). The framework gives any
  connection a limit on the messages waiting in its thread's queue, and the reactor stops reading the connection
  while that many wait; one read hands on at most 64 messages, so a flooded connection no longer holds its reactor
  (BUG-0238).
- **A cancel of many orders is carried out in pieces of 2,000**, so cancelling a session's orders, or the book, no
  longer stops the matching engine for the whole cancel (BUG-0255).
- **Cancel on disconnect is carried out by the venue, where the orders are.** A member's instruction travels with its
  session, and its orders are cancelled when its grace period runs out (BUG-0090, BUG-0091, BUG-0239).
- **Every command is checked once against the WAL** by the leading sequencer, in one place; a command sent again
  after a change of leader is answered from the WAL, and both gateways refuse a reused ClOrdID (phase 9).
- **The reactor writes a connection's waiting messages with one `sendmsg()` call.**
- **Whether the order path allocates from the heap can be established on demand**, with
  `scripts/heap_allocation_count.py` (BUG-0087).
- **`scripts/target_platform.py`**: on Rocky Linux 8 and Red Hat Enterprise Linux 8, a relative path in an
  environment file's `[paths]` section carries the platform's suffix, so `devenv.py`, `deploy.py` and the
  operator's tools find the directory the build staged into there (BUG-0041).
- `build.py --compiler` (the project builds and passes its tests with clang 14), `--keep-going` and `--skip-tla`;
  `scripts/check_doxygen.sh`, which checks the documentation comments in about two seconds;
  `scripts/cpu_affinity_report.py`; and the 99.9th percentile in Grafana and the latency report.

### Changed

- **The matching engine and the sequencer hold their memory from the start of the day.** The matching engine locks
  its order map and its open-order region into memory before it is ready, and the sequencer locks its record of
  command identifiers; either refuses to start, saying so at Critical, if the memory cannot be locked. The host must
  allow the venue's user to lock that much memory (`docs/operations/locked_memory_requirement.md`). Removing an order
  from the order map now shifts later entries back instead of leaving an erased mark, so the map is never copied
  during the day (BUG-0028).
- **The sequencer's order path no longer calls the heap allocator**: the leading sequencer keeps no map of which
  session placed each order, reports waiting for the follower stay in the memory they arrived in, and the following
  matching engine keeps its reports in a block allocated at the start (BUG-0131, BUG-0270, BUG-0271, BUG-0274).
- **A pool is added to a queue's allocator without a lock**, as a TLA+ model, `docs/framework/tla/PoolChain.tla`,
  checked with TLC, shows to be safe; a queue that has to grow is logged at Error and counted (BUG-0127).
- **The sequencer and the matching engine are each divided into parts with one job each** (phase 10), with no
  measurable cost.
- **Leases are renewed between messages, however much work is queued**, and an instance asking to lead sends its
  request again every renewal interval until a voter grants it. An ordinary change of engine leader holds orders for
  about 2.4 seconds instead of 4.8.
- **The arbiter writes leaders' statements on a thread of its own** (BUG-0142), and the WAL keeps four segments ready
  so that the writing thread never waits for its helper (BUG-0130).
- **When no matching engine could be trading within the longest recovery the venue does by itself, the halt cancels
  the book and rejects the orders held** (R-0117, `docs/availability/voided_commands.md`, section 5.3). A halt stays
  until an operator lifts it.
- **A gateway refuses a cancel itself with a session-level Reject**, and keeps no list of open orders (BUG-0072).
- **The development environment keeps the WALs, the small synced files and the open-order regions on a disk of their
  own, mounted `lazytime`** (`/nvme` here, through `PUBSUB_WAL_ROOT`), which removed stalls of up to 1.5 seconds
  (BUG-0228, BUG-0243).
- **A component whose thread fails stops with exit status 1**, as one that refuses to start does (BUG-0278).
- **An execution report's envelope says which command produced it**, `produced_by_seq_no`, and a following matching
  engine compares its reports with the leader's under it (BUG-0263).
- **The build uses release 1.8.0 of the TLA+ tools**, in place of 1.7.4. The Rocky 8 image takes the jar from the
  host, `docker build --build-context tla2tools=$THIRDPARTY_DIR/tla2tools-1.8.0`, and checks its checksum: release
  1.8.0 is a pre-release that its project rebuilds under the same name, so a download no longer matches the build the
  models were checked with. A Rocky 8 container is run with `--ulimit memlock=-1:-1`.
- Every runnable Python script parses its arguments with argparse; large decimal literals in C++ use digit
  separators, which `check_standards.py` enforces.

### Removed

- **The absence rule and its setting, `[absence] absence_limit_seconds`**, with
  `CancelBookReason::UnableToMatchTooLong` and the `CancelBook` field `halt_if_orders_cancelled`. The halt for the
  limit on automatic recovery, 10 seconds, cancels the book instead.
- **The sequencer's replay mode** (phase 10).
- **The gateways' `[open_order_pool]` settings**, with the gateways' lists of open orders (BUG-0072).

### Fixed

- **A following matching engine took itself out of service for a cancel that answered no member's command**, and a
  follower taking the lead never sent such cancels that it had kept (BUG-0263).
- **Open orders were never cancelled at the end of the day**, and their members never told (BUG-0132).
- **A trading day's files were taken as a restart on the next day** (BUG-0137).
- **The leading sequencer lost its lease to a backlog under overload** (BUG-0251, BUG-0252, BUG-0279): a record
  read from far back in the WAL was reread on the sequencer's own thread, and a flood of work starved the lease tick.
- **A slow sync recording a new epoch could use up the lease just granted**; the epoch is now written before the
  request to lead (BUG-0228).
- **A statement the leader relied on was lost on a change of active arbiter** (BUG-0230).
- **A follower whose WAL had lost its first segment file was not sent every record again** (BUG-0210).
- **A price or quantity could overflow**; each is checked by its characters alone (BUG-0095).
- **Single fixes:** an engine whose region was made with a different capacity refuses to start (BUG-0211); the
  sequencer reconnects at once to a restarted engine (BUG-0237); the gateways keep their authentication connections
  open with an answered heartbeat (BUG-0244); with high availability off, every secondary instance refuses to start
  (BUG-0061, R-0163); the administrators' file is readable only by its owner (BUG-0236); the first run of the COMPID
  editor asks for a one-time secret from the host (BUG-0189); and the scripts that deploy and run the venue find the
  install directory on Rocky and Red Hat 8 (BUG-0041).
- `scripts/tla_trace_pages.py` failed on about one run in four, a race in TLC 2.19 fixed in release 1.8.0 (BUG-0220).
- While no matching engine led, a member was told nothing about the orders it sent. Orders are now held for at most
  5 seconds; past the limit on automatic recovery the venue halts, rejects every order it held and cancels the book
  (BUG-0197).

### Known limitations

- **52 bugs are open, 4 of them high severity**; `docs/bug_list.md` lists them.
- A `WalRecord` written by 0.5.0 is not read by 0.6.0. No WAL outlives the version that wrote it, because every
  trading day starts with none of the previous day's files.

## [0.5.0] - 2026-11-01

New features are frozen while the design is restored, phase by phase, under `docs/history/recovery_plan.md`.
Phases 1 to 7 of that plan are finished, and phase 8, in which both matching engines apply the WAL, is
under way: its first design is built, and the first three of the five steps of its second design,
`docs/availability/voided_commands.md`, are built. The entries below describe the venue as it now is.
`docs/releases/v0.5.0.md` gives the highlights and what to change when upgrading.

### Added

- **The plan for restoring the design**, `docs/history/recovery_plan.md`, and one list of design
  principles, `docs/design_principles.md`, that every change is judged against. The plan moves the
  high availability machinery out of the sequencer and the matching engine and into the library,
  one reviewed phase at a time, and returns to the bug list only after that.
- **The build enforces the principles about threads.** `check_standards.py` refuses a lock in
  venue code unless a named list permits it, with its reason, and refuses a raw `std::thread`. In
  Debug and sanitizer builds, `ThreadConfinementCheck` refuses a second thread on the WAL writer,
  the slab allocator, the ring buffer, the incremental rehash map, the gateways' session tables and
  the reactor's tables. Each check was made to fail on purpose before it was relied on.
- **Leadership is decided by a majority, with leases.** An instance leads only while a majority of
  three voters grants it a lease: the two instances that may lead, and a third that never leads.
  The promises each voter makes are kept across a restart. The lease classes and their messages are in the
  library, and the arbiter and the witness are a voting service configured with the pairs they vote
  in. The design is `docs/availability/majority_leases.md`.
- **TLA+ models, checked with TLC**, of the high availability design, of rule 11 (a follower that
  lacks orders the matching engine has acted on cannot lead), and of the slab allocator's reclaim,
  the queue of empty slabs, the pool allocator's free list and the hand-over of a follower to new
  records. The build reproduces the counterexamples the models found and writes a page stepping
  through each. The findings are `docs/availability/tla/findings.md`.
- **The library has a replicated WAL with one writing thread.** The sequencer runs on it. On the
  follower, the leader's records are written by that one thread only, and the locks and flags that
  existed for a second writing thread are gone.
- **The library's WAL can be followed**, on a thread of its own, paced by the connection. The
  matching engine and the publishers catch up through it, and no catch-up reads the WAL on the
  thread that sequences orders. A publisher is served only by the leading sequencer, only up to the
  last record committed, and after a change of leader by the new leader.
- **The leading sequencer sends the publishers each committed record from a copy kept in memory**,
  instead of reading it back from the WAL and checking its checksum again for each publisher. Their
  share of the sequencer thread's time falls from 17.3% to 5.6%, and the order's round trip is
  unchanged. Two settings size the copy: `[wal] records_kept_for_publishers` and
  `bytes_kept_for_publishers`. The design is `docs/availability/publishers_sent_from_memory.md`.
- **Test events.** Each component sends events saying what it did, on a connection a test opens,
  only when the test started it with a `[test_events]` section. The events are defined in the DSL,
  and a new generator writes plain Python from it, checked byte for byte with Java against the C++
  one. No high availability test reads a Quill log to decide whether it passes. The design is
  `docs/availability/test_events.md`.
- **Every command sent while the sequencers change leader is answered once.** A gateway keeps each
  command until a report answers it, and sends it again to a new leader. A new leader forwards the
  reports its predecessor never did, and a rejoining follower's WAL is repaired to be a copy of its
  leader's.
- **Per-session throttles** in both gateways: how many new orders, amends and cancels a session may
  send each second, provisioned per member. A refused cancel is answered with an
  OrderCancelReject, not a rejected order.
- **The binary gateway checks what it passes on**, as the FIX gateway does.
- **`ha_test.py --secondary-engine-first`** runs the scenarios with both matching engines from the
  start a venue is in after any failover of the engine: the secondary is started first, and the
  primary only once the secondary leads.
- **Scenarios 78 and 79** kill the leading matching engine while the other is caught up and waiting
  to learn its role, and require the engine that takes the lead to catch up first and to hold exactly
  the orders the member was told are open. Scenario 79 has the book cancelled on the first promotion,
  and is marked as expected to fail (BUG-0199). A scenario can name the engine started first.
- **Scenario 80** restarts a matching engine with a long WAL to catch up on, and has the second
  sequencer connect in the middle of the catch-up, which must finish without the stream going
  backwards (BUG-0200).
- **`wal_replay_check`** reads a sequencer's WAL, applies its commands to a fresh matching engine state
  machine, and compares every report it produces with the report the WAL holds, field by field.
  `ha_test.py` runs it after every scenario in which no engine cancelled its book or halted by its own
  decision, including those in which engines restart or change roles. Commands after the last one
  the WAL holds an answer to, whose answers were in flight when the venue stopped, are counted and
  not compared. Each report's WAL record now says which command it answers (`answers_seq_no`).
- **A fuzzing test of the matching engine's state machine**, `MatchingEngineStateMachineFuzzTest`:
  random new orders and cancels, with the book checked after each against a model of the rules, and
  a second state machine required to answer every command alike.
- **`identifier_to_position`** turns a matching engine OrderID or ExecID back into the position in the
  WAL it was made from, given the identifier secret and the trading date, for support staff.
- **Scenario 83** starts the two matching engines with different identifier secrets, and requires the
  one that leads to bar the other, as scenario 82 does for different region capacities.
- **Scenario 82** starts the two matching engines with different region capacities, and requires the
  one that leads to bar the other, the other not to take the lead when the leader is killed, and the
  restarted leader to lead and bar its peer again.
- **Scenario 81** holds the leading sequencer's connection for reports to a FIX gateway down, through
  a relay the script controls, while a member sends orders, and requires every report to reach the
  member exactly once when the connection is made (BUG-0202).
- **Measurement of the order path, stage by stage**: an order is timed at every point on its way
  through the venue, the inter-thread hand-off and the socket crossing are measured in both halves,
  and a Grafana dashboard, kept in the repository as a source file, shows where an order's time goes.
  `scripts/measurement_machine.py` switches the machine in and out of a state fit to measure on, and
  `perf_run.py` refuses to run without it. The findings are `docs/operations/latency_findings.md`.
- **A reactor can poll instead of sleeping**, and finds a send by itself without a system call.
- **A FIX load client**, so that the two gateways can be compared under the same load.
- **The functional specification as an EPUB 3 e-book**, built with the PDF by `make -C docs/book`,
  or alone by `make -C docs/book epub`. A build file, `docs/book/book.mk4`, removes a stray word that TeX4ht's support for the
  glossaries package writes at the top of the first page, which also made that page invalid XML. `make -C docs/book check` builds
  it and reads it with `scripts/check_epub.py`, which requires a valid EPUB container and every page
  to parse as XML, because the conversion always prints errors from TeX4ht's support for the
  glossaries package and its output cannot say whether it succeeded.
- **The design for publishing to an external messaging system** (OAR),
  `docs/pubsub/oar_external_stream.md`. Not built.
- **A follower matching engine checks its reports against the leader's.** As each of the leader's
  reports reaches the WAL, the follower compares it with its own report of the same command. On a
  difference, or when it has kept as many reports as it has room for, it says so at Error, counts it
  (`follower_report_differences_total`), stops asking to lead, and marks its open-order region
  unusable so that, restarted, it rebuilds its book from the WAL; the leader trades on. Scenario 89
  tests it with two engines holding different identifier secrets.
- **A limit on how long the venue recovers by itself.** While no matching engine can trade, the
  leading sequencer adds to the time it has had none how long the catch-up under way will still take,
  from how fast the reading thread is sending it. When the two together pass
  `[recovery] automatic_recovery_limit_seconds`, 10 seconds, it writes a `TechnicalEvent` that halts
  trading, with the new reason `RecoveryTooLong`, and tells the gateways, whose `OrderAcceptance`
  now carries a reason; they refuse new orders and cancels saying the venue is halted while it
  recovers. Nothing is cancelled, and a person must lift the halt. This is the halt BUG-0197 asks
  for; scenarios 85 and 86 test it (`docs/availability/far_back_catch_up.md`, section 5).

- **A command can be voided by a later command in the WAL.** `VoidCommands` names commands no engine is to
  apply; an engine rejects a voided new order to its member and answers a voided cancel with the order's status.
  Every engine is told of each void before it reaches the command it names, and an engine that applied a command
  before learning of its void refuses to lead and marks its region unusable. The sequencer keeps the list from its
  WAL, and `wal_replay_check` reads the voids first (`docs/availability/voided_commands.md`, step 1).
- **A command that crashes both matching engines is voided, and the venue goes on.** An engine records in its
  region the command it is applying; one that finds, restarted, that it died applying a command asks its peer
  whether it applied it, and, if not, asks the leading sequencer to void it. The member is sent a rejection saying
  the matching engines stopped applying the order, and every other order is answered as usual. Scenario 90 tests
  it, and scenario 91 an engine that died on a command its peer applied, which is not voided (step 2; BUG-0193,
  part 2).
- **Scenario 93** makes the leading matching engine act as if its lease ran out and was at once granted again,
  with the new `[test_events] lose_and_regain_lease_after_cl_ord_id`, and requires it to lead again.

### Changed

- **While no matching engine leads, orders are held, and refused after five seconds.** The leading
  sequencer holds every order and cancel it writes while no engine leads, and sends them to no engine,
  not even one that follows the WAL: every engine is sent records only up to the position released. The
  engine that next leads is caught up to that position and then sent the held orders live, so each
  member is sent a first report, not one marked as a possible repeat. Once no engine has led for
  `[recovery] orders_held_at_most_seconds`, 5 seconds, declared once in each environment, the gateways are
  told to refuse new orders until one leads; this replaces the 45-second and 250,000-order limits.
  `OrderAcceptance` now carries the count of orders held and how long no engine has led. Scenario 92
  tests it, and every scenario reports how long it held orders while no engine led
  (`docs/availability/voided_commands.md`, sections 5.1 and 5.2; BUG-0174 fixed).
- **Both matching engines are run on each scenario's WAL**, step 6 of phase 7: after the replay check,
  `ha_test.py` runs each engine in turn on a copy of the WAL, catching up from an empty book, and
  `wal_replay_check --engine-reports-after --engine-runs` requires every report each sends to be the
  one the replay produces, once from each.
- **A matching engine whose region cannot be used rebuilds its book from the WAL and carries on**,
  part of step 4 of phase 7, cancelling nothing, where the WAL reaches the first command of the trading
  day; where it does not, an engine about to lead asks the leading sequencer for a `TechnicalEvent`
  that halts trading (`HaltRequest`), and cancels nothing. R-0123 is reworded to match. Every cancel of
  the book and every halt is now a command in the WAL; the engine's own cancel of every order is gone.
- **The leading sequencer measures how long no matching engine could trade**, part of step 4 of phase
  7, and when that is longer than `[absence] absence_limit_seconds`, now in the sequencer's
  configuration and declared once in each environment, writes a `CancelBook` command that cancels
  every order and halts trading if it cancelled any (R-0117). After the whole venue was down it
  measures from `engine_routed_at`, a stamp beside its WAL. The matching engine no longer measures
  its own absence, and `[order_book] absence_limit_seconds` is gone.
- **Whether trading is halted is kept in the matching engine's region**, set and cleared by commands:
  a `CancelBook` that asks to halt, and the technical event of `docs/venue/trading_phases.md`, now a
  message, `TechnicalEvent`, which the engine applies. The follower engine is sent each change with
  the book, and a catch-up refuses new orders while halted, as the engine that served did. The
  region's header holds a value of its owner's where it held a time stamp, and its version is 4.
- **Cancelling the book on promotion is a command in the WAL**, part of step 4 of phase 7: a promoted
  engine asks the leading sequencer for a `CancelBook` command naming the position it caught up to,
  which cancels the orders placed at or before it and keeps any placed after it, and which an engine
  catching up later applies too. The sequencer can write commands of its own
  (`SequencerThread::write_own_command`).
- **A failure while the matching engine applies one command costs that command**, step 5 of phase 7:
  an exception thrown while a new order or a cancel is applied is caught, the command is rejected as
  one the venue could not process if it had changed nothing and answered nothing, and the engine
  goes on to the next command.
- **The matching engine's OrderID and ExecID values are made from positions in the WAL**, step 3 of
  phase 7 (`docs/availability/deterministic_matching_engine.md`, section 3). An order is named by the
  sequence number of the new order that placed it and a report by its command's sequence number and
  its place among that command's reports, scrambled with FF1 and written as a letter and 16
  hexadecimal digits, for example `E3F9A0C21D4B7E605`, in place of `ME-ORD-N` and `ME-EXEC-N`. The
  keys are derived from a secret, `[identifiers] secret_file` in each engine's configuration, which
  `deploy.py` writes where none exists, and the trading date, which the leading sequencer writes on
  every new order and cancel (`trading_date` on `WalRecord`). A command without a trading date is
  refused, as one without a time is. The engines exchange a fingerprint of their secrets with their
  other settings, and the one that leads bars a peer whose secret differs.
- **The matching engine applies the same commands the same way**, step 2 of phase 7
  (`docs/availability/deterministic_matching_engine.md`, section 5):
  - an OrderID is made from the sequence number of the new order that placed the order, so every
    engine gives an order the same OrderID; the open-order region's records hold that number, and
    the region's header now records the format of its records, so a region written by a build that
    stored something else is refused;
  - a cancel of every order reports them in the order they were placed, not the order of the map;
  - a command's time comes only from its WAL record, and a command without one is refused with
    TransactTime zero;
  - the two engines exchange their settings when they connect, and the one that leads says, through
    the lease statements, that a peer configured differently may not lead.
- **The lease statements can start a leadership by saying the peer may lead** (`PeerStatementsFlag::
  SayWhenPeerMayNotLead`), for the matching engine pair; the sequencer pair still starts by saying the
  peer may not.
- **The matching engine's handling of commands is a class of its own**, `MatchingEngineStateMachine`,
  apart from its connections, its lease agent and its timers. Given a new order or a cancel, with its
  sequence number, time and session, it changes the book and produces the reports, and reads no clock.
  It has unit tests of its own, and the engine behaves as it did. This is step 1 of phase 7, a
  deterministic matching engine (`docs/availability/deterministic_matching_engine.md`).
- **The functional specification's side margins** are 18mm on the left and 16mm on the right of every
  page, so that the text is 176mm wide.
- **Histograms are recorded without a lock.** prometheus-cpp takes a mutex for every observation,
  and the scrape takes the same one; the framework's histograms no longer use it on the order path.
- **The promise recorder takes no lock and never writes on a thread that handles orders.**
- **A report the sequencer cannot route, because the member's session is connected to no gateway
  that has told it so, is counted** in `sequencer_reports_dropped_unbound`, and the first for each
  session is logged as a Warning.
- **The matching engine logs each accepted order at Debug, not Info.** At Info the line cost 226
  bytes per order. A test learns that an order was accepted from the `OrderOutcome` test event, and
  `perf_run.py` and `callgrind_run.py` from the engine's counter `orders_processed_total`.
  The lines the matching engine and the FIX gateway write for each cancel are at Debug too, and so
  is the FIX gateway's copy of each session-level message it sends, which included every
  heartbeat. `perf_run.py` no longer lowers the matching engine's level for a `--profile` run.
- **`perf_run.py` and `callgrind_run.py` clear the WALs, the open-order regions and the lease
  records before they start the venue**, unless given `--keep-state`, so that no run starts on what
  the run before it left.

### Fixed

Eighty-one bugs are closed since 0.4.0, and 128 recorded; `docs/bug_list.md` describes each. Among them:

- **A matching engine whose lease ran out and was at once granted another stayed a follower while it led**
  (BUG-0218): it took the answer to its request to lead as the end of following, and acted on no order the
  sequencer sent it. What a catch-up is for is now one value, so asking to lead replaces following again.
- **The build in the Rocky 8 container stopped before compiling anything** (BUG-0219): five scripts imported
  the TOML parser at module scope, which Python 3.8 lacks, so they could not answer `--help`. They import it when
  they first read a file, and the venue is again built and tested with gcc 8.5, the RHEL8 target's compiler.
- **The FIX gateway left the matching engine's text out of every execution report** (BUG-0217), so a member
  sent a rejection was told only the reason code.
- **Orders sent while the sequencers changed leader were lost without a reply** (BUG-0103), and an
  order in the new leader's WAL that the matching engine never received was never applied
  (BUG-0115).
- **A sequencer that took the lead numbered new records with numbers its WAL already held**
  (BUG-0105), and one that stopped leading kept the orders it had sequenced (BUG-0097).
- **A follower that rejoined after missing about a million records stopped the venue answering
  orders** (BUG-0155), and a follower wrote replicated records out of order under load and damaged
  its WAL (BUG-0123, BUG-0147).
- **Locks were taken on the order path** (BUG-0124, BUG-0125, BUG-0126).
- **One send that could not complete stopped a process sending on any connection** (BUG-0112), and
  a burst of sends to a full socket lost the sends that had to wait (BUG-0117).
- **The reactor could leave the last command of a burst unseen** until another arrived (BUG-0170),
  and a thread freeing a slab's last chunk could read the slab after it was destroyed (BUG-0157).
- **A damaged WAL entry silently dropped the rest of its segment** (BUG-0106).
- **An execution report produced while a session had no connection was dropped** and nothing
  delivered it later (BUG-0088).
- **After a sequencer restarted and then took the lead, members were not told of the orders the
  matching engine accepted** (BUG-0182). When a link to a sequencer comes up, each gateway now
  announces every session it holds.
- **A sequencer that leads before every gateway has announced its sessions holds the reports for
  sessions it does not know of**, and sends them when the session is announced (BUG-0190). Each
  gateway ends its announcements with the new message `SessionsAnnounced`.
- **A matching engine caught up and waiting to learn its role took the lead without catching up
  again**, and lost every order accepted while it waited, telling no member. It now catches up
  before it leads unless it already leads (BUG-0198).
- **A matching engine starting while a long catch-up was under way asked again when the second
  sequencer connected**, the leading sequencer started the stream again, and the engine waited 15
  seconds before asking once more. A connection made during a catch-up is now asked alone
  (BUG-0200).
- **`ha_test.py` sent the FIX test client a newline after each command key.** The client takes
  every key as a command, and printed "Command not found" for each newline into the output the
  reports are read from, sometimes in the middle of a field; at 100,000 orders four reports were
  not counted.
- **`ha_test.py` cleared the WALs only before a run**, so each scenario after the first started on
  a WAL holding every earlier scenario's records, and an engine catching up from its start applied
  all of their orders. It now clears them before every scenario (BUG-0201).
- **`perf_run.py` and `callgrind_run.py` decided what the venue did by reading Quill logs**, and
  assumed the configured primary of each pair led. They now wait on test events until whichever
  instance leads each pair is ready, profile those instances, and read every count from counters;
  both gateways publish their running totals as counters (`gateway_orders_received_total` and six
  more). Two of the counts read from logs had been zero in every run (BUG-0191).
- **`perf_run.py` exited 0 after reporting FAIL** on the FIX gateway, so `release_check.py`, which
  gates a release on its exit status, passed a run that had lost orders. It now exits 1.
- **A matching engine restarted after its peer cancelled the book on promotion still held the
  cancelled orders**, and could lead holding them, because the cancels were reports, which a
  catch-up does not send an engine. Scenario 79 now passes (BUG-0199).
- **A matching engine that was down for longer than the absence limit while the other engine traded
  cancelled its book and halted** when it came back, because it measured its own absence, not the
  venue's. New scenario 84 keeps the following engine down past the limit and requires that nothing
  is cancelled (BUG-0146).
- **A matching engine whose region could not be used never rebuilt its book from the WAL**: it asked
  to be caught up with no position, was sent nothing, and halted trading although the WAL reached the
  first command of the day. Scenario 52 now requires the book rebuilt and every order kept (BUG-0208).
- **The two matching engines started differently, by which one was configured as primary**, so with
  the secondary leading first a restarted secondary never caught up from the WAL while its peer led,
  and three scenarios failed. Both now start with no role, catch up when the first sequencer connects,
  and say they lead or follow only once a lease settles it. An engine refused a lease by both voters,
  because each has promised its vote to the peer, now stops asking for a lease period and follows,
  where it could ask for many seconds and never settle that it follows (BUG-0195).
- **A matching engine that asked again to be caught up applied again what it had already applied**,
  refusing each order it held as a duplicate and each later command as out of sequence, with a report
  to the member for every one. It now asks from the last command it applied, passes over a command it
  has applied, and ignores records of an earlier answer, which it tells apart by a request number the
  sequencer echoes on a new message, `WalFollowStarted`, sent before the first record (BUG-0212).
- **With high availability off, the sequencer caught up an engine or a publisher on its own thread**,
  unpaced, until the framework closed the connection. It now has a reading thread in every
  configuration (BUG-0172).
- **Saying how far the engine's reports had been forwarded read every report held for an unannounced
  session, for every record written**, which slowed the sequencer to about 1,200 records a second
  while many reports were held, and each report dropped from the full room was logged as a Warning of
  its own. A position at or before every held report is now kept as they come and go, and the dropping
  is said once for each run of drops (BUG-0213).
- **A matching engine catching up from far back sent a report again for every order it applied**, and
  the flood kept the leading sequencer's thread so busy that it lost its lease without noticing. The
  leading sequencer now tells an engine, as it starts to catch it up, the last command the WAL holds
  every report of, and the engine sends no report for that command or any before it: those reports
  are already in the WAL and reach their members through the sequencers. The setting
  `[catch_up] send_every_report`, false everywhere, sends them all, for the test that compares two
  engines' reports with a replay (BUG-0176).
- **The follower matching engine's book was a copy sent by the leader**, which lost every change made
  while the link between the engines was down, and was sent only by the engine configured as primary.
  A follower engine now applies every command from the WAL itself: it is sent every committed record,
  checks that none is missing, and sends no report, keeping each until the WAL holds the leader's; on
  taking the lead it sends those the WAL lacks. Scenarios 87 and 88 test both (BUG-0187, BUG-0188).
- **A promoted matching engine cancelled every order it inherited**, by the setting
  `open_orders_on_promotion = "cancel"` that every environment deployed, and an engine whose lease ran
  out while it was starting was taken for a promoted one and cancelled what it recovered. A follower
  engine applies the WAL itself, so the book it takes the lead with is the one the members were told
  of: it keeps every order, and the setting, the `BookUpdate` copy of the book and the request for a
  cancel on promotion are gone. R-0073, an open order survives a failover, is met (BUG-0143).
- **A halt was lost when the matching engine restarted, or failed over to the follower**, which was
  never told of it, so the venue went on accepting orders that R-0023 says only a person may allow
  again (BUG-0206).
- **The order book's map lost an order while it migrated to a new table**, so a cancel of that
  order was refused as unknown and a second order with its ClOrdID was accepted. A slot the
  migration empties is now a tombstone (BUG-0205).
- **A matching engine that restarted or was promoted issued ExecIDs already used that day**, because
  they came from a counter that started again at zero in every process. Every engine now names a
  report by the position of its command in the WAL (BUG-0139).
- **An order applied during a catch-up was applied by a different path from one applied live**, which
  left its TimeInForce and ExpireTime off the book and its acknowledgement, ignored a duplicate
  ClOrdID silently, and sent no report for a cancel of an order the book did not hold. One path now
  serves both (BUG-0204).
- **A leading sequencer dropped every report for a gateway it had no connection for reports to**,
  at a start until its first retry succeeded and after any break in that connection, and the member
  was never told about orders the venue had acted on. It now holds them, up to 16 MB and 32,768
  reports for each gateway, and sends them once the connection is made. Scenario 18 now requires the
  reports for a dead gateway to be held rather than dropped (BUG-0202).
- **The ThreadSanitizer build did not compile**, and it checked the mutex variant of the queue
  rather than the lock-free one the venue runs (BUG-0150, BUG-0160).

### Known limitations

- **80 bugs are open, 18 of them high severity**; `docs/bug_list.md` lists them.

## [0.4.0] - 2026-09-14

Development is paused after this release. `docs/project_status.md` says what works, what is known
to be wrong, and what was to come next.

### Added

- **A matching engine keeps its open orders across a restart.** The book is held in a
  memory-mapped region of fixed-size records, `MappedSlotStore`, that outlives the process: an
  order is written to it as it is accepted and taken out as it is cancelled, and a published
  position says how far the records can be trusted. A restarted engine reads the orders back -- a
  thousand recovered in 56 ms, and all 943 cancels then sent were accepted -- asks the sequencer
  for everything after its position, and checks it received exactly as many records as the
  sequencer says it sent before it acts. Where the venue could not match for longer than
  configuration allows and orders were open, the engine cancels each one, tells the member that
  placed it, and halts. `ha_test.py` scenario 50 holds it.
- **`order_book.open_orders_on_promotion`**, `"cancel"` or `"keep"`, states what a promoted
  matching engine does with the book it inherits. It is required in every deployed configuration
  and set to `"cancel"` everywhere, because nothing yet establishes that the follower's copy of the
  book is complete.
- **`scripts/launch.py` restarts the one process it starts**, and `devenv.py --supervised` starts
  each component under it. The launcher knows nothing about topology or roles; the arbiters still
  decide who leads. An instance that interrupts the venue twice is not restarted again: a matching
  engine restarts in about 3.5 seconds, well inside its peer's 15-second promotion timeout, so a
  flapping engine never fails over and the venue simply keeps losing service. A component killed
  by a crash signal is reported as a crash, with the `coredumpctl` commands that keep its
  backtrace.
- **The venue checks the sequence numbers a member sends.** A number above the expected one is
  answered with a ResendRequest and nothing past the gap is processed; a lower number with
  `PossDupFlag=Y` is discarded; a lower number without it ends the session. An unanswered
  ResendRequest is repeated every five seconds, three times in all, and then the session ends. The
  member's inbound position is carried across a gateway change. Before this, an order numbered 50
  when 3 was expected was accepted. `scripts/fix_raw_client.py`, a client with no session layer
  that sends whatever bytes it is told to, drives scenario 41.
- **Orders the venue cannot process are refused.** The sequencer sends `OrderAcceptance` (PDU 127)
  to every gateway when the current deferral has lasted too long or grown too large, and to each
  gateway as it connects. While it says so, a NewOrderSingle or an OrderCancelRequest is answered
  with an ExecutionReport carrying `ExecType=8` and a reason, rather than acknowledged and never
  answered. The sequencer reports an outage by its age, a Warning every five seconds, instead of
  an Info line per deferred order, and the gateway's health line runs on a timer so it keeps
  reporting while nothing progresses. Scenario 42 holds it.
- **High availability scenarios**, 57 in all. Scenarios 24 to 39 restart each component of each
  pair, with and without a launcher, in each role; 48 stops a whole machine; 50, 53 and 54 cover
  orders open across a restart, orders taken while an engine was away, and a catch-up race.
  `ha_test.py` refuses to start while a port is still held, and names the process holding it.
- **A functional specification**, `docs/book`, built with `make -C docs/book`. 139 requirements
  with permanent identifiers, each giving its reason; 24 are verified by a named `ha_test.py`
  scenario. `make check` fails on an identifier not in the ledger, a requirement with no reason, a
  scenario that does not exist, and a gap citing a defect the bug list records as closed.
- **Metrics**: `wal_append_nanoseconds` on the sequencer, with whether the next log segment was
  ready in time; the size of the matching engine's order book; and both gateways' pool
  statistics.
- **Diagnostic tools.** `thread_offcpu.py` separates the reasons a thread is not running, explains
  the kernel functions it catches on ext4 and XFS, and reports the filesystem and mount options of
  each file the process writes. `deployment_freshness.py` warns when the deployed venue predates
  the source. A violated precondition carries the stack trace that reached it, through cpptrace.
  `check_doc_claims.py` binds a sentence in the documentation to the fact in the source that
  proves it. The memory monitor can follow one process, keeps the whole run on the chart, and
  freezes the display without pausing the recording.
- **`IncrementalRehashMap`, a hash map that grows without ever rehashing the whole table in one
  operation.** The framework offered pool and slab allocators for objects with a message lifecycle
  and nothing for long-lived state that grows, so every application keeping state -- an order book,
  a session table, a subscription registry -- eventually stalls a reactor callback thread on a
  doubling. The matching engine's book stalled 96 ms at 2^21 entries, 733 ms at 2^22 and over a
  second at 2^23. This moves entries a few slots at a time, spread over the operations that follow,
  searching both tables while the move is in flight; the worst case for one operation is a probe
  plus eight moves, whatever the size of the map. Thread-confined by design and now by check: under
  `PUBSUB_ITC_FW_THREAD_CHECKS`, set for Debug, ASan and coverage builds, it records the thread that
  first touches it and throws `PreconditionAssertion` if another one does. The matching engine's
  order book now uses it.
- **`GrowthReportingAllocator` has unit tests**, where it had none: thresholds, the high-water mark
  not going backwards, a null reporter, and the reporter surviving a container's rebind, which is
  the path every real use of it takes.

### Changed

- **Every script lives in `scripts/`.** The repository root holds none.
- **High availability is one switch, `[ha] enabled`.** Nine component configurations expand
  `${ha_enabled}` from that one value. Before, `devenv.py --no-ha` skipped the arbiters while every
  configuration still enabled high availability, so the sequencer waited for an arbiter that never
  came and forwarded no orders.
- **A leader renews a `LeadershipLease` with the arbiter**, not a heartbeat, and a lease expires.
  An arbiter keeps an instance that already leads as leader rather than re-applying the cold-start
  rule. An arbiter that can see neither its peer nor the witness promotes itself only if it holds
  the lower identity and has never seen its peer active, so two arbiters cannot both act on the
  same silence.
- **The leadership epoch survives a restart**, for the sequencer and the matching engine, so a
  restarted pair no longer reuses a generation the venue has already spent.
- **The write-ahead log keeps its history.** A snapshot deleted every earlier segment -- about
  3,669 segments gone against one snapshot -- so a recovery could not ask for its tail. Nothing
  reclaims segments now; see Known limitations.
- **The next log segment is created and filled ahead of the writer**, on a helper thread. The
  filesystem holding the sequencer's log must be mounted `lazytime`, as
  `docs/operations/filesystem_requirements.md` explains, and the build scripts set
  `PUBSUB_WAL_ROOT` per platform.
- **cpptrace is a new third-party dependency.** Where the build host cannot reach git, libdwarf and
  cpptrace build from hand-copied tarballs.
- **A header's namespace mirrors its directory, and a Doxygen block is preceded by a blank line.**
  `check_standards.py` checks both.
- **A duplicate ClOrdID is logged at Info, not Warning.** The specification requires a member
  unsure of an order to resubmit it under the same identifier and the venue to refuse it, so the
  likeliest cause is both sides behaving correctly.
- **`devsetup.py` deletes this platform's older release artefacts** before making a new one,
  keeping `--keep-releases` of them.
- **The gateway pool metric `pool_chain_length` is renamed `pool_segments`.**
- **The documentation is arranged in chapters**, one directory each, with `docs/README.md` as the
  way in.
- **`--no-pylint` describes what it now skips** -- all project Python, not just the DSL -- in both
  `build.py` and `devsetup.py`. The gate widened in 0.3.0 and the help text did not follow.
- **`deploy.py` and `devenv.py` take `--db-port`**, forwarded by `devsetup.py` and
  `build-release-deploy.py` so that a build+release+deploy run can name the port. The RHEL8 host
  target host runs its cluster somewhere other than 5432, and the credential export failed there;
  `PGPORT` could not help, because both scripts pass the environment file's port explicitly and
  an explicit argument beats an environment default. The override is applied to the parsed
  environment, so `create_db.py`, `export_credentials.py`, the `${db_port}` placeholder and the
  admin service's JDBC URL all follow it together.
- **`AllocationGrowthReporter` moved to its own header.** It is what a growing structure reports
  through; whether it does so via an allocator is a separate question, and `IncrementalRehashMap`
  holds one directly. `GrowthReportingAllocator.hpp` includes it, so nothing downstream changes.
- **`GrowthReportingAllocator` no longer declares a nested `rebind` struct.** That is the C++98
  spelling, deprecated on `std::allocator` in C++17 and removed in C++20; `std::allocator_traits`
  synthesises the rebound type by substituting the first template argument, and every consumer --
  `tsl::robin_hash` included -- goes through the traits.

### Fixed

- **0.3.0 would not build or run on an RHEL8 target host**, in five separate ways, none of which
  the `rocky` release stage could have caught: it reproduces the gcc 8.5 compiler and nothing
  else about that machine. The pylint gate failed on `R0022 useless-option-value` -- a complaint
  about the message filter, which the message filter cannot suppress -- raised by a newer pylint
  over two stale `bad-whitespace` disables in `sca.py`. Twenty-two DSL tests failed on NFS during
  scratch-directory cleanup, *after* passing, because a dlopen'ed `.so` is silly-renamed to
  `.nfsXXXX` rather than unlinked. `prometheus-cpp` was not found, that tree naming and placing it
  differently. The PostgreSQL port was hardcoded as `"5432"` in `perf_run.py`, `callgrind_run.py`,
  three `psql` calls in `ha_test.py` and `db/liquibase.properties`. And a failed `--sudo-postgres`
  reported an exit code with no detail. See `docs/bug_list.md` for each.
- **An errors-only pylint gate is no longer failed by a non-error.** `run_command` takes
  `tolerated_exit_bits`; pylint's exit status is a bitmask of finding categories, so a gate that
  asked for errors now fails on errors alone. A check retired by some future pylint stops the
  build no longer.
- **`create_db.py` and `export_credentials.py` take their default host and port from libpq's own
  `PGHOST`/`PGPORT`**, so a cluster that is not on localhost:5432 needs one exported variable
  rather than an edit per script. An explicit `--db-port` still wins, and `deploy.py` and
  `devenv.py` go on passing `[db].port` from the environment file.
- **`deploy.py` checks `[admin_service] db_url` against the `[db]` section** and refuses to deploy
  when they disagree. The two name one database and were held together by a comment; missing one
  gives a deploy that succeeds while the Java admin service alone cannot connect.
- **A failing step says what failed.** `create_db.py` repeats the command and its captured stderr,
  `devsetup.py` names the step that failed rather than exiting bare on its status, and `devenv.py`
  says that a refused database connection used the details in the environment file.
- **Growing the order book stalled the matching engine** for 733 ms at 2^22 entries and over a
  second at 2^23, after which 1,167,392 of 9,556,000 orders were never accepted.
- **Leadership went wrong whenever a component restarted.** A restarted primary matching engine
  adopted leadership before asking the arbiter, then discarded the answer. The sequencer routed
  orders to the instance named primary rather than the one leading, and then down the connection
  the role announcement arrived on. Replication ran only from primary to secondary, so the pair
  survived one failure and not two. An engine with no reachable arbiter waited forever instead of
  taking the degraded path. Serving a startup catch-up moved the live order routing to the
  restarting instance, and a thousand orders sent in that window were matched by nothing. An
  engine catching up at startup sent members their reports and then served nobody. And an engine
  that caught up while waiting for an arbiter had lost its only way out of waiting.
- **The sequencer stalled for up to 557 ms** on the thread every order passes through, waiting for
  the ext4 journal to allocate blocks for a new log segment.
- **The application test suites were never run by the build**: 90 tests across five suites. They
  are discovered now, and all pass.
- **FIX sessions.** A resend filled numbers that had held a Logon or a heartbeat with execution
  reports, so one number went out carrying two messages. The sequencer kept a session's old
  numbering after a Logon with `ResetSeqNumFlag=Y`. A gateway wound its inbound counter back over
  the Logon that bound the session. And a cancel report removed nothing from the gateway's open
  orders, because it looked up the cancel's ClOrdID rather than its OrigClOrdID.
- **Framework.** A shutdown that abandoned a thread returned from `main` and destroyed static state
  underneath it; it now aborts, leaving a core with the abandoned thread's stack. An outbound
  connection lost to a socket error, rather than a clean close, was never retried. Tearing down a
  connection with a blocked raw send read the wrong field of the stashed command, and the
  exception stopped the gateway. Warming a mapped region read each page, which left the write
  fault on the order path.
- **Tools and gates.** `check_docs.py` accepted anchors Doxygen cannot resolve and ignored untracked
  files. The Doxygen warnings gate was off on RHEL8, whose 1.8.14 does not understand
  `FAIL_ON_WARNINGS`, and is now conditional on the version. Scripts needing the plotting stack
  could not answer `--help` without it, and the build skipped them rather than failing.
  `perf_run.py --profile` implies the binary gateway, and an unreadable order count is reported as
  not verified rather than as lost orders. `deploy.py` no longer reports doing nothing in the same
  words as success. `create_db.py` uses the Unix socket when already running as the postgres user,
  and four of five RHEL8 startup faults in the database scripts are fixed. The fix-test-client's
  SpotBugs and JaCoCo gates pass again. The book's requirement checks run on Python 3.8. Tests
  write their files to real disk rather than `/dev/shm`, where a test of block allocation could
  not fail.

### Removed

- **`start_fix_seq_system.py`**, superseded by `devenv.py`, and `get-for-copilot.sh`.
- **`[matching_engine] ha_enabled`**, replaced by `[ha] enabled`.

### Known limitations

- **33 bugs are open, 12 of them high severity**; `docs/bug_list.md` lists them. Among them: a
  degraded promotion advances a generation the arbiter never learns (BUG-0085); an execution
  report produced while a session is unbound is never delivered (BUG-0088); a restarted gateway
  stops honouring cancel-on-disconnect (BUG-0090); and the venue has no way to declare a trading
  halt (BUG-0065).
- **The write-ahead log retains everything, and nothing reclaims it** (BUG-0048). Reclaiming waits
  on a decision about how long history must be kept.
- **115 of the 139 requirements in the specification have no scenario checking them** (BUG-0068).
- **The release check was run with `--quick`, and two stages failed.** The coverage baseline
  predates this release and the 38 changes in function coverage are unreviewed. The Rocky stage
  stopped before compiling, because `build.py` runs each script's `--help` under `python3 -S`,
  which hides `tomli` on the container's Python 3.8; this release is unverified under gcc 8.5.
  `docs/releases/v0.4.0.md` has the details.

## [0.3.0] - 2026-08-10

### Added

- **The build checks the top-level scripts.** `pylint` ran against two package directories,
  so every script in the repository root — the ones that deploy the venue and run the tests —
  was checked by nothing at all. They are now linted for **errors**, and each must answer
  `--help` without failing. Both gates are green as added; the style warnings are recorded in
  `docs/bug_list.md` rather than fixed, and raising the bar to include them is the stated
  resolution there.
- **A trading-day load profile.** `perf_run.py --profile profiles/trading_day.toml` runs a shaped
  day -- pre-open, an opening auction at the ceiling, steady morning, a sustained elevated hour,
  a midday lull, an afternoon burst and a close above the ceiling -- with a cancel stream so the
  book reaches a working size instead of only growing. Phase rates are fractions of a measured
  ceiling, so the same profile means the same thing on a different machine. It is the reason
  almost everything else in this release was found: nine runs of up to two hours each, exercising
  the framework through load transitions no steady rate produces.
- **The order round-trip histogram is charted as percentile bands over time**, against a stated
  ceiling, with an exact count of the orders that exceeded it -- refused rather than estimated
  when no bucket bound sits on the ceiling value.
  - `--from` / `--to` scope a chart to one run or one incident. `--since MINUTES` could only frame
    a window by arithmetic against the current time, and a chart spanning two runs made its own
    breach total meaningless.
  - Under `--graphic`, a strip along the top of each band chart reports the time and latency
    under the pointer, and says `no data at this time` over an interval where nothing was
    observed rather than reading a value off the cursor's height.
- **Bucket bounds now cover a third regime: an order caught across a failover.** A trading-day run
  put 223,824 orders (1.87%) past the old 5s top bound, where the histogram could say only "more
  than five seconds" -- the `_sum` series puts their mean at 62s or more. Bounds extend to 250s,
  deliberately coarse above a minute, so the overflow bucket returns to meaning "beyond anything
  anticipated".
- **The order book's growth is visible.** `GrowthReportingAllocator` warns as the book's storage
  doubles; previously it reached 9.9 GB and was OOM-killed having logged no memory warning at all.
  A resource monitor samples every component's RSS to `resource_usage.csv` for the length of a run.
- **A coverage baseline**, reported and never gated. `coverage_baseline.py` with a committed
  baseline, a release stage that fails on a stale baseline rather than on a number, and the
  policy written down in `docs/testing.md`.

- **A reconnecting member is sent the execution reports it missed.** A ResendRequest is now
  answered with the real reports, carrying `PossDupFlag=Y` and `OrigSendingTime`, and only the
  administrative remainder is gap-filled -- the split FIX actually prescribes. Previously every
  ResendRequest was answered with a blanket `SequenceReset-GapFill`: the session survived and
  the member was told nothing about what had happened to its orders.
  - **Sequence continuity across a reconnect**, without which a member never asks. A session's
    outbound number is reported to the sequencer when it unbinds and handed back when a gateway
    binds it, so a reconnect -- to the same instance or to the backup -- continues the member's
    numbering instead of restarting at 1. `ResetSeqNumFlag=Y` is honoured, for the member that
    wants the opposite.
  - **The replay is a filtered WAL scan**, not a second copy of anything: every report is
    already in the WAL with its originating session on the envelope. Measured at 18 ms to scan
    a 4 MB retained WAL and return 3,223 records for one session. The sequencer returns the
    most recent records up to the gap width the member described -- what a member misses is the
    tail of its stream, so serving the oldest matches first fills the gap with ancient history
    and never reaches what it actually missed.
  - New `SessionBoundAck`, `SessionReplayRequest`, `SessionReplayRecord` and
    `SessionReplayComplete` PDUs. Live reports arriving mid-resend are held and delivered
    behind it, so the numbered sequence the member is being handed stays ordered.
  - **Limits, stated plainly:** only execution reports are replayable and only while the WAL
    retains them; there is no outbound message store; the remembered sequence numbers do not
    survive a venue restart; the binary gateway is unchanged, having no session layer to hang a
    resend on.
- `binary_client` gained `--cl-ord-id` and `--cancel` (step 5), and the FIX encoder gained
  optional `PossDupFlag`/`OrigSendingTime` for resends.


- **A session is now an identity, not an address, and its reports follow it.** A member that
  reconnects -- to the same gateway instance or to its backup -- receives execution reports for
  orders it placed on the connection it has lost, and can cancel orders it left resting. Neither
  was possible before: an order was filed under the connection it arrived on, which is a socket
  on a gateway process, so it died with the connection and did not exist at the backup at all.
  - The sequencer's routing entry is split in two: `seq_no -> session identity`, and
    `session identity -> current destination`. The destination is resolved when a report is sent
    rather than remembered when the order was placed.
  - The identity is `(comp id, protocol)`. An instance failover moves a session between instances
    of one protocol, so the instance cannot be part of it; a FIX and a binary session sharing a
    comp id are two sessions, so the protocol must be.
  - Gateways announce sessions to the sequencer with new `SessionBound` / `SessionUnbound` PDUs.
    An unbind naming a connection that is no longer the current one is ignored, so a fast
    reconnect cannot be unbound by the old connection's late notice.
  - The matching engine's book key (`OrderKey`) and its `BookUpdate` replication carry the
    identity, and the engine no longer stamps a destination on any report -- on the
    cancel-on-failover path any address it remembered would name the process that just died.
- `binary_client` gained `--cl-ord-id` and `--cancel`, so a second run on a new connection can
  cancel an order the first one placed. That is how the above was verified from a client rather
  than from a log.

- **Sessions are provisioned against gateway instances.** A comp id gains a primary and an
  optional backup gateway instance (`pubsub_comp_id.primary_gateway_instance` /
  `backup_gateway_instance`, editable on the admin service's comp-id form), and both gateways
  refuse a logon that arrives at an instance the session is not provisioned for. The values
  travel the same path as cancel-on-disconnect -- database, `export_credentials.py`,
  `credentials.toml`, authentication service, `AuthenticationResult` -- so they arrive with the
  session rather than needing a lookup the gateway has no database access to make.
  - They name an *instance*, not a protocol: instance 1 of the FIX gateway and instance 1 of the
    binary gateway hold the same position in their own protocol, and the pinning applies to
    whichever the member speaks. This keeps the authentication service protocol-agnostic.
  - **Not pinned means any instance**, and is the default: both columns are nullable, and null
    means the member expressed no preference. No existing comp id is locked out by the change.
  - The refusal has its own binary `LogonOutcome::NotProvisionedForInstance`, and the FIX Logout
    text names the instances the member should be using. Reusing `AuthenticationFailed` would
    have sent members off rotating a password that was never the problem.
- **Fixed: the authentication service was discarding per-comp-id provisioning on every credential
  change.** `persist_credentials` rewrites `credentials.toml` in full from its SCRAM map, so an
  admin setting, removing or restoring any credential silently stripped every member's
  cancel-on-disconnect settings and left them on gateway defaults, with nothing in any log to say
  so. It now writes the session policy back out beside the credential it belongs to.

- **Cancel-on-disconnect now has a grace period** (`[cancel_on_disconnect] enabled` and
  `grace_period`, defaulting to on and 30 seconds, in both gateways). A dropped session's
  resting orders are held rather than cancelled, and if the same comp id reconnects inside
  the window nothing is cancelled at all. Previously the whole book went the instant a
  socket closed, so a member whose connection blipped came back flat -- and a gateway
  failure flattened every book on the instance, the high-availability mechanism producing
  exactly the outcome high availability exists to prevent.
- GoodTillCancel and GoodTillDate orders are never cancelled on disconnect; they were
  placed to outlive the session. A clean FIX Logout still cancels immediately, since a
  member that logs out has said what it wants.
- **Cancel-on-disconnect is provisioned per comp id**, not only venue-wide. Two new
  `pubsub_comp_id` columns reach the gateway on `AuthenticationResult`, so they arrive with
  the session. The grace period is nullable and null is *not* zero: null defers to the
  gateway's configured default, zero cancels immediately. Editable on the admin service's
  comp-id form.
- **The matching engine echoes `TimeInForce` on execution reports.** It previously did not,
  which is what made the exemption above impossible to implement.

- **The binary gateway now runs as two instances, `binary_order_gateway_a` and
  `binary_order_gateway_b`**, for the same reason the FIX gateway does: losing one
  instance should not take every session on that protocol with it. The sequencer
  carries four `[[gateway]]` entries in dev — FIX 1 and 2, binary 1 and 2 — and
  routes each execution report back to the instance its order arrived on. Only the
  `_a` instance of each protocol is deployed outside dev; the `_b` entries are
  configured but disabled.
- **`perf_run.py --gateway-instance` now applies to the binary gateway too**, not
  only to FIX. The load generator's target port is read from the chosen instance's
  deployed configuration rather than from a constant in the script, so it cannot
  drift from the deployment.

### Changed

- **Reactor queue pool sizes are configurable per environment.** Every application carried
  `[event_queue_pool]` and `[command_queue_pool]` as literals, so no environment could tune them,
  and the values had drifted apart by three orders of magnitude between components doing the same
  job. Behaviour is unchanged except for the matching engine publisher, whose queues were still at
  the framework default of 1,024 and exhausted repeatedly under load.
- **The reactor's inbound slab is 256 KB, up from 64 KB.** A slab stays mapped while any one of its
  chunks is outstanding, so worst-case retention rises with slab size; 256 KB keeps that four times
  lower than 1 MB while giving four times the headroom of 64 KB.
- **`pubsub_metrics.py --application` is required wherever Prometheus is consulted**, and there is
  no longer a fallback to a built-in component table. The table describes this venue, so offering
  it when an application returned no series answered a question about pubsub that the caller did
  not ask -- listing component names that do not exist for them.

- **`perf_run.py --clients N` now gives each FIX client its own comp id**, credential and
  generated session config, as the binary load client already did. N clients under one comp id
  are one session to the venue, and f8test numbers its ClOrdIDs from one in every process, so
  under an identity-keyed book all but the first client's orders would be duplicates. It only
  worked before because the book key included the gateway connection id.
- Log lines that `ha_test.py` and `perf_run.py` assert on now carry a `TEST CONTRACT` comment at
  the source. The harness matches log text across seven processes, which makes the wording an
  interface no compiler checks; 24 sites in the matching engine, sequencer, arbiter and both
  gateways now say so where the line is written.

- **Both gateways renamed so the name says the protocol and the job.**
  `order_gateway` is now `fix_order_gateway` and `binary_gateway` is now
  `binary_order_gateway`. The old names said which wire format a gateway spoke, or
  didn't, but neither said what kind of gateway it was — and order entry is not the
  only kind a venue needs. A gateway carrying nothing but risk-parameter changes
  should not have to compete with members placing orders, and naming the existing
  pair for what they actually are leaves room for that without a second rename
  later. The change runs all the way through: directories, binaries, CMake targets,
  namespaces, class names, config files, component names, deployed paths and docs.

### Fixed

- **A FIX logon arriving before the gateway's sequencer links were up waited five seconds for a
  session the venue had already granted.** The gateway sends the Logon reply only once it knows
  where the session's numbering stands, which it learns by announcing the binding to the
  sequencer. That announcement is a PDU, and a member logging on while the gateway was between
  outbound connect retries had it dropped for want of anywhere to send it — with nothing to ask
  again when the links came up milliseconds later. The session was not lost: a five-second
  timeout opened it regardless. But it opened it on numbering the sequencer never confirmed, and
  the gateway's own warning says what that costs — *a member expecting a higher number will see a
  low sequence and disconnect*. The gateway now re-announces every session still awaiting its
  numbering as each sequencer link is established, down the link that has just come up. The
  five-second path remains as a backstop and is no longer the ordinary way out of the race.
  Measured against a reproduction that starts the venue with no sequencer at all: the retry goes
  out 14µs after the link comes up and the session establishes 756µs later, where the fallback
  would not have fired for another second.
  - The re-announcement is deliberately not sent to both sequencers. One arriving at a leader
    that already holds the binding is read as the previous session having died, which raises the
    resume figure by the reports since the last one plus an allowance — right for a real
    failover, wrong for a retry.
  - **`ha_test.py` could not have caught this even with a longer wait.** Its logon budget was
    three seconds against that five-second fallback, so the scenario was failed two seconds
    before the venue had finished trying, and reported as a timeout — which points at the
    gateway or the authentication service rather than at what happened. Raising the budget alone
    would only have taught the test to bless the degraded path, so both halves were done
    together: the budget is now eight seconds and documented as an upper bound rather than an
    expectation, and a session that establishes only because the fallback fired is now reported
    as its own outcome and fails the scenario. A session opened on unconfirmed numbering was
    previously indistinguishable from a healthy one at the instant of logon; the two diverged
    later, on the member's side, where no test was looking.
- **The coverage baseline named the directory the project used to live in.** `coverage_baseline.py`
  trimmed the checkout's path prefix off each file by searching for the literal
  `pubsub-project-10-copilot/`. Once the project was moved out of that directory the marker
  matched nothing, every path stayed absolute, and all 302 files read as new — so the release
  check reported a stale baseline and said not to tag, when coverage had not moved at all
  (function coverage identical, four lines' difference across two files the tool already
  describes as run-to-run variance). The prefix is now taken from the script's own location, and
  both sides are resolved through symlinks so a checkout reached by one still matches. A named
  directory was only ever going to be right until the project was moved.
- **The Rocky container deployed its gcc-8.5 binaries over the development host's install tree.**
  `devsetup.py`'s build, release and stop steps qualify their directory by target platform;
  its deploy step took the destination from the env TOML, where `install_dir = "installed"` is
  unqualified — correct for a real target host, wrong as the last step of a sequence whose other
  three had agreed on `installed-rocky8/`. Because the release check bind-mounts the repository
  into the container, the deploy overwrote the host's binaries with ones whose `RPATH` points at
  a path that exists only inside the container, and they then failed to start with exit 127. The
  stage that caused it passed; the damage surfaced in the two stages that ran afterwards.
  `devsetup.py` now resolves the staging directory once and passes it to `deploy.py`. On the
  development host it resolves to `installed`, so nothing there changes.
- **The release check asks whether the system can start before spending ten minutes proving it
  cannot.** A new `runnable` stage runs `ldd` over every installed binary, under the same library
  path `devenv.py` launches components with, and reports the unresolved names. Without it, a tree
  of binaries from the wrong platform surfaced as `ha` reporting 0 of 23 scenarios failed — which
  reads as a catastrophic regression in the high-availability code, and was every component
  dying at startup with exit 127. The stage takes 0.2 seconds.
- **A release artefact now says which platform it was built for.** The name carried no platform
  tag, so the container's tarball sat in the shared `release/` directory indistinguishable from a
  host build — and both scripts that deploy one picked "the newest", which after a release check
  is the container's. `release.py` appends the platform tag, and `devsetup.py` and
  `build-release-deploy.py` select by platform rather than by date. `build-release-deploy.py`
  additionally deleted the unqualified `installed/` before building, so in the container it would
  have removed the host's tree outright. Names on the development host are unchanged: only a
  cross-compiled artefact is qualified, as with the staging directory.
- **`perf_run.py --gateway fix` could never have run.** `run_fix8_session()` referenced
  `prefix`, which is a local of `main()` and was never passed in, so the FIX performance path
  died with `NameError` the moment it reached the matching engine's metrics port. Found by
  `release_check.py`, which is the only thing that runs it.
- **Eleven scripts had a usage block that was not their docstring**, including `deploy.py`,
  `devenv.py`, `ha_test.py` and `release.py`. A `from __future__ import annotations` preceding
  the triple-quoted block demotes it to an ordinary string expression, so `__doc__` was `None`
  — and eight of those scripts pass `__doc__` to argparse as the description. Their `--help`
  printed usage and options with no explanation of what the script was for.
- **The slab allocator had a hard limit on how much a process could ever receive.** Registry slots
  were issued monotonically and never reused, and the slot indexes a fixed directory -- fixed
  because deallocating threads read it without a lock -- so 262,144 slab rotations was a ceiling on
  the bytes a process could handle in its lifetime: **16 GiB at the then-default slab size**. A
  gateway put roughly 14.3M messages through in 113 minutes. Slots are now recycled through an
  intrusive free list, and `SlabHandle` carries a generation so a handle outliving its slab is
  rejected rather than freeing into the slab that replaced it. Measured: 100,000 messages and
  1,000,000 messages now cost the same three slots.
- **The empty-slab drain tripwire fired on elapsed time alone.** A machine under memory pressure
  descheduled the gateway's reactor thread, and the tripwire threw on its first iteration against
  an empty queue -- blaming "a corrupted lock-free queue state" while its own diagnostics reported
  nothing of the sort. The gateway died and its order-entry port with it. The condition now
  requires both a spent budget and a loop that has actually spun.
- **The idle-connection reaper tore down the pre-warmed failover link.** The matching engine's
  order listener is pre-warmed so a promoted secondary can reconcile without a connect delay, but
  on the secondary it carries no data, so the reaper closed it every 600 seconds -- destroying the
  pre-warming it exists to provide, and logging a WARNING every ten minutes in a healthy venue.
- **The band chart drew a line through intervals with no data.** Prometheus omits empty regions
  from a range query, so two samples three hours apart were adjacent points and the line between
  them read as steady latency across a period when no venue was running.
- **`--application` never reached metric discovery.** Its default bound at import, so the flag set
  a global, was reported faithfully in every message, and never reached the query.
- **The band chart's breach count could be hidden by its own bars**, reading 20,354 where the
  value was 720,354 -- an order of magnitude, to a glancing reader.
- **A build directory left behind by a renamed target broke coverage capture**, with an error that
  named standard-library headers and pointed nowhere near the cause.

- **`ha_test.py` scenario 17 opened its fresh session under the baseline comp id.** Since the
  matching engine keys an order on `(comp id, protocol, ClOrdID)`, and f8test numbers its
  ClOrdIDs from one in every process, every recovery order collided with one still resting on
  the book and was correctly rejected as a duplicate. The fresh logon now uses its own comp id.
  A regression introduced by the step 5 re-keying and missed at the time, because the step 5
  sweep did not include scenario 17.

## [0.2.1] - 2026-07-31

A patch release fixing three separate failures on the RHEL8 target. **v0.2.0 does
not build on RHEL8**; this release does. There are no functional changes.

All three shared a cause: each was a property of the *target toolchain* rather than
of the source, so a development machine could not see any of them, and no unit test
could have caught them.

### Fixed

- **`fix_codec` did not compile under gcc 8.5.** `FixReject::describe` used
  `snprintf`, and gcc 8.5 rejects it under `-Werror=format-truncation` at a call
  site with a small constant capacity — which the test suite deliberately
  provides, because truncation there is the documented behaviour. Replaced with
  `fmt::format_to_n`, which has the same bounded, non-allocating contract but is
  not a printf format string. Newer gcc does not emit the diagnostic at all, which
  is why the development build stayed green.
- **The Python lint gate disagreed between machines.** pylint 3.3 split
  `too-many-arguments` into a total count (`R0913`) and a positional count
  (`R0917`); a `disable` comment written before the split no longer covered the
  new check. `_emit_dump_value` now takes keyword-only arguments, which satisfies
  the check honestly rather than widening the suppression — `expr`, `out` and
  `indent` are all strings, so a transposition at a call site would silently emit
  wrong C++.
- **The pybind11 round-trip tests failed to load their extension.** The harness
  compiled a shared object into the system temp directory and `dlopen`ed it from
  there; `/tmp` is mounted `noexec` on the target, so the mapping was refused and
  every test failed with `failed to map segment from shared object` after building
  perfectly. The extension is now built under the project's own build tree, which
  also satisfies the rule that a build produces nothing outside the project
  directory. The load failure now explains itself, naming `noexec` and SELinux,
  rather than repeating dlopen's cryptic wording.

### Changed

- **The printf family is banned project-wide in favour of fmt**, with the rule in
  `coding-rules-for-ai-chatbots.txt` and enforcement as `check_standards.py`
  check 26. All 84 remaining call sites converted. A printf format string is
  unchecked against its arguments, so a mismatch is undefined behaviour rather
  than a diagnostic. The rule names which member of the family to use —
  `format_to_n` for a caller's buffer, `format_to` to append, `print` for a
  stream, and `format` only where a `std::string` was wanted anyway, since that
  one allocates — and carves out signal handlers, where neither fmt nor printf is
  legal and `write(2)` is the only correct answer.
- **`pylint` and `pybind11` are now pinned in the Python dev extras.** Neither was.
  pybind11 was not even declared, despite three test modules being unable to run
  without it, which is why it was simply absent on the RHEL8 host and why two
  machines ended up four major versions apart.

### Added

- **`release_check.py`** — a pre-release gate, deliberately not part of a normal
  build. It checks the working tree is committed, that the version agrees across
  `CMakeLists.txt`, both README references and the CHANGELOG, runs the coding
  standards and a full build with nothing skipped, and **builds under RHEL8's
  gcc 8.5 in the Rocky container**. It states plainly what it cannot cover: the
  container shares RHEL8's gcc but not its Python, so it would have caught the
  first of the three failures above and neither of the others.

### Known limitations

Unchanged from 0.2.0: the order gateway remains a single point of failure,
in-flight execution reports do not survive a client reconnect, hot-path cores are
allocated but not quiet, and `ResendRequest` / `SequenceReset-GapFill` remain
untested under load. See the 0.2.0 entry for detail.

## [0.2.0] - 2026-07-30

Second tagged release. The headline is a **second order-entry gateway**, which makes the
venue multi-gateway for the first time, and a **declared CPU core layout** that replaces
greedy, start-order-dependent core claiming. FIX message construction is now derived
entirely from a FIX data dictionary rather than hand-written, and both web UIs have lost
their CSS framework.

### Added

- **Binary order gateway** (`applications/binary_gateway`) — a second front door onto the
  same venue, speaking internal DSL-generated PDUs with no FIX layer, authenticated with
  SCRAM-SHA-256. Ships with a load generator, and the fix-test-client gained a gateway
  selector so a session can be pointed at either. Multi-gateway execution-report routing
  works via `origin_gateway_id` on the `WalRecord` envelope, covering WAL replay, the
  matching engine book, and `BookUpdate`.
- **Declared CPU core layout** — a per-machine manifest in the environment TOML declares
  which components run on each host, and a machine-invariant `hot_path_rank` declares the
  order in which entitlement to a good core is surrendered, with whole rank groups admitted
  atomically. `deploy.py` runs on the target host, reads the real topology and resolves rank
  to core ids, so one declaration works on a 32-core workstation, a 20-core machine or a
  small VM. Every process now starts masked to a background pool and the reactor explicitly
  *promotes* the threads that earn hot-path cores, so forgetting a thread is harmless
  instead of silently costly. `CpuRegistry` is reduced from an allocator to a record and
  cross-installation collision detector.
- **`cpu_audit.py`** — checks every running thread's real affinity mask from `/proc`
  against the layout, and classifies what else can run on the hot-path cores by what can be
  done about it (per-CPU kernel threads, steerable IRQs, ordinary userspace needing
  `isolcpus`). `--strict` exits non-zero, so a measurement run can be gated on a quiet
  machine.
- **FIX PDU generation from the data dictionary** — `dd_to_dsl` generates full-message DSL
  from `applications/fix_orders.dd.xml` at build time, and the pipeline now runs on
  100%-DD-derived PDUs. FIX repeating groups (`NoUnderlyings`, `NoPartyIDs`) are carried
  end to end, echoed onto the execution report by the matching engine.
- **`WalRecord` as the pipeline envelope** — routing metadata (`gateway_session_conn_id`,
  `origin_gateway_id`) travels on one envelope on the wire and on disk, rather than being
  re-derived per hop.
- **Repeating-group-aware FIX validation** in `fix_codec`, and a reusable repeating-group
  walker that de-duplicates group descent.
- **`callgrind_run.py`** performance tooling; `topic_probe` now subscribes to a list of
  topics including all.
- **fix-test-client order entry** — a full New Order Single form with repeating groups, a
  blotter showing session and admin messages with a heartbeat toggle, and a message-type
  column.

### Changed

- **Both web UIs dropped Pico.css.** The fix-test-client needed no replacement — its own
  `style.css` already was a dense native-desktop look, and Pico had been layered on top of
  it with a third stylesheet to undo the damage. The admin service, which genuinely
  depended on Pico's classless styling, gained a hand-written `static/desktop.css` styling
  the same markup; no templates changed beyond the stylesheet link. Operator branding via
  `brand.css-file` continues to work through documented custom properties that replace the
  `--pico-*` variables it used to target.
- **Gateway logging made symmetric** across the FIX and binary gateways, so a comparison
  between them measures protocol rather than log volume.
- **Timers identified by integer `TimerID`**, dropping timer names from the hot path.
- **Service names interned to a `ServiceID`** off the reactor command hot path.
- **Generated code moved out of the source tree** — FIX PDU codegen renamed off "equity"
  and emitted into the build directory, so a clean build fully regenerates.
- **Doxygen runs without `dot` on the RHEL8 family**, for much faster documentation builds.
- **TLS status corrected** in `docs/design/secure_comms.md`: TLS is implemented with
  OpenSSL and in use — the order gateway exposes an encrypted FIX listener via `[fix_tls]`
  and the authentication service listener is TLS-secured with optional mutual TLS —
  superseding the earlier "ready to wire up" note. The README gained a Security (TLS and
  SCRAM) section, version/licence/C++ badges and a current-version line.

### Fixed

- **Order gateway dropped echoed repeating groups** from the client-facing execution
  report, and used a fixed-size encode buffer for it. Now growable.
- **A `FixField` was used after the underlying cursor advanced** during group extraction.
- **Deployed paths could escape the install tree**, and CPU pinning could fail silently.
- **Two unresolvable anchor links and three further gaps** were making the Doxygen build
  red; `doxygen` now runs clean in the Rocky image under `WARN_AS_ERROR`.
- **Coverage reporting overstated function coverage.**
- **Admin service: New User and Edit role returned HTTP 500.** `users/form.ftl` used a
  `?:` ternary, which Freemarker does not have, so the template never parsed. Neither page
  had ever rendered.
- **fix-test-client blotter row colours** had been painted over for a month by an opaque
  table-cell background.

### Removed

- **Fixed-size encode buffers**, everywhere they remained, replaced by measure-then-fit or
  grow-and-retry against a reusable buffer. A `check_standards` guard now fails the build
  on new ones.

### Documentation

- **[Gateway High Availability](docs/availability/gateway_ha.md)** — a new design document
  recording the agreed direction for gateway redundancy: sessions **pinned to a primary and
  backup instance** rather than pooled any-of-N, and in-flight execution reports surviving
  a reconnect. **This is direction, not code — it is planned for 0.3.0 and none of it is
  built in this release.** The gateway remains a single point of failure.
- The **"N-way pooled redundancy"** claim in `wal_and_ha.md` is **withdrawn**. It was never
  implemented, and it stopped matching the code when execution-report routing moved to the
  gateway-local `gateway_session_conn_id`.
- New design documents for CPU pinning and its anti-affinity problem; the roadmap's
  near-term list pruned of items already done.

### Known limitations

- **The order gateway is a single point of failure.** One instance is run, and the code
  cannot yet express a second: `origin_gateway_id` names a protocol rather than an
  instance, and the sequencer's gateway endpoints are scalars. See the design document
  above.
- **In-flight execution reports do not survive a client reconnect**, even to the same
  gateway. There is no outbound message store; every `ResendRequest` is answered with a
  blanket `SequenceReset-GapFill`. Cancel-on-disconnect *is* implemented, so orders do not
  linger on the book behind a dead session.
- **Hot-path cores are allocated but not quiet.** An affinity mask reserves a core *for* a
  thread; it does not reserve it *from* anything else. On a workstation without `isolcpus`,
  interrupt handlers and ordinary userspace threads still share those cores. Run
  `cpu_audit.py --strict` before trusting any latency measurement.
- **`ResendRequest` / `SequenceReset-GapFill`** remain untested under load.

## [0.1.0] - 2026-07-23

First tagged release. `pubsub_itc_fw` is a low-latency, multi-threaded, event-driven
C++17 application framework built around the reactor pattern.

### Added

- **Reactor core** — an epoll-driven event loop with CPU-pinned application threads,
  inter-thread communication over lock-free MPSC queues, and `timerfd`-based timers.
  No heap allocation on the hot path: pool, bump, and slab allocators throughout, with
  zero-copy inbound and outbound PDU paths.
- **Write-ahead log (WAL)** — a segmented, mmap-backed, single-writer append-only log
  with a scan-from-zero / stop-on-damage replay model and a cursor abstraction. Shared
  as a primitive by the sequencer and the topic publisher.
- **Topic-based publish/subscribe** — fan-out with replay, backed by the WAL and paced
  by TCP (no per-record acks; the WAL is the backlog). Page batching, explicit and
  recoverable slow-consumer handling, a separate control channel, and leader-only
  publishing. Topic identity is generated from the DSL. The Matching Engine Publisher
  (MEP) is the reference publisher; `topic_probe` and the `TopicSubscriberThread` base
  are the reference subscribers.
- **High availability** — component-specific composition of shared primitives:
  arbiter-elected leader/follower with lease + epoch fencing, point-to-point WAL
  replication with two-tier commit, a PSA + witness arbiter pool, cancel-on-failover for
  the matching engine, an N-way gateway pool, and an active/active authentication service.
- **Binary serialisation DSL** — a Python code generator emitting self-contained C++17
  (and Java) encode/decode headers with zero-copy decode on little-endian hardware,
  deterministic wire sizes, and allocator-friendly decoding; sub-100 ns round-trip on
  typical messages. Includes generated structured `to_string` / `toString` dumps.
- **`fix_codec` library** — an hffix-style zero-copy FIX reader, writer, and
  dictionary-driven validator (SessionRejectReason rules, per-message permitted-tag
  bitset, perfect-hash tag lookup), generated from FIX XML data dictionaries.
- **Secure communications** — TLS via OpenSSL memory BIOs and SCRAM-SHA-256 authentication.
- **Sample applications** forming a minimal exchange-system skeleton: order gateway
  (FIX 5.0 SP2 connectivity), sequencer, matching engine, matching engine publisher,
  authentication service, admin service, arbiter, witness, `topic_probe`, and a Java
  fix-test-client.
- **Documentation** — a design/reference documentation set under `docs/`, including the
  pub/sub and WAL designs, and a Doxygen API reference.
- **RHEL8 build support** — verified to build and test on the RHEL8 target (Rocky 8,
  gcc-8.5, JDK17, Maven 3.5.4) via a Docker image: 731 C++ tests, 246 DSL tests, and
  both Java artifacts build cleanly.
