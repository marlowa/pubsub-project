# The open bugs judged against the principles {#bug_review}

Every entry in the
[bug list](bug_list.md) that is open is judged here against the design principles in
[design_principles.md](design_principles.md) and against the code as it is now. The review fixes nothing
itself: what it gives is a judgement for each open entry, with the evidence for it, and an order of work
agreed with Andrew. An entry that is closed is no longer listed here; its record is in the bug list.

## Summary

There are 61 open entries, and each is judged below. The figures:

| Judgement | Entries |
|---|---|
| Breach of a named principle | 2: BUG-0128, BUG-0119; and 1 more if its cause proves to be in the venue: BUG-0184 |
| Partly done | 4: BUG-0121, BUG-0134, BUG-0283, BUG-0069 |
| Decision needed from Andrew | 3: BUG-0229, BUG-0322, BUG-0329 |
| Decided, and waiting to be built | 2: BUG-0048 and BUG-0113, the recovery service |
| New requirement | 10 |
| Investigation | 20 |
| Test or tool | 11 |
| Defect that breaks no principle | 9: BUG-0309, BUG-0328, BUG-0334, BUG-0342, BUG-0343, BUG-0344, BUG-0354, BUG-0355, BUG-0359 |

**The decisions that would unblock the most.**

1. **What the recovery service does with reports a member never received** (BUG-0113). How long a member's
   execution reports are kept for resends is decided (R-0008, 8 November 2026): the recovery service keeps the
   most recent 100,000 messages for each comp id, and answers a resend request for anything older with a FIX gap
   fill. That settles resends, which ask again for messages already sent. It does not settle reports produced
   while a member had no connection, which were never sent and cannot be answered with a gap fill. **Decided on 22
   November 2026: the recovery service keeps every report not yet delivered to a session, however many**, its room
   sized from the open-order capacity. This decides the recovery service's design, and through it BUG-0048 (reclaiming the WAL during the day), BUG-0121's
   start-up time, and BUG-0209's scenario.
2. **What happens to members' orders when the venue's own gateways are down** (BUG-0281). **Decided on 22 November
   2026: the cancel-on-disconnect grace period runs on whatever the cause,** as it does now.
3. **How long the leading sequencer holds a report for a session connected nowhere** while a configured gateway
   instance has not announced its sessions (BUG-0258). **Decided on 22 November 2026: only a session still open is
   held;** an ended session's reports go to the WAL and reach the member when it logs on again. Built on 23 November,
   and BUG-0258 is closed.
4. **Which of two remedies for repeated reports from a restarting engine** (BUG-0250). Decided on 22 November 2026,
   and found unnecessary on 23 November: the flood does not happen, and BUG-0250 is closed.

**The order of work**, agreed with Andrew on 22 November 2026:

1. The small breaches, each with an obvious remedy: BUG-0272, BUG-0249 and BUG-0286 are closed.
2. The partly done entries with little left: BUG-0278 and BUG-0065 are closed, halting one instrument having moved
   to BUG-0242; BUG-0262 is closed; BUG-0279's scenario is written, and Andrew decided on 22 November 2026 that the
   FIX gateway is bounded as the binary one is, by its thread stopping taking orders from a member's bytes while the
   limit on unanswered commands is reached. Built on 23 November, and BUG-0279 is closed.
3. The four decisions above, each put to Andrew with its background and options. All four decided on 22 November 2026.
4. The breaches that need a short design first: BUG-0127 (closed 24 November) and BUG-0128 (the framework's two locks), BUG-0119
   (shutdown), BUG-0273 (the matching engine's held reports, closed 3 December) and BUG-0131's remainder (closed 28 November).
5. BUG-0121 (start-up time), then the recovery service with BUG-0048 and BUG-0113, the largest piece of work.
6. Then the new requirements, the investigations and the tests and tools, in the order Andrew chooses.

**The work now**, agreed with Andrew on 22 December 2026: four entries, in this order, ahead of every other, BUG-0068
included.

1. [BUG-0203](bug_list.md#bug_0203), widened from the logons where it was seen: every place in the venue's code that
   gives a message's buffer back to the reactor is checked for fields read from the buffer afterwards, since the same
   mistake in the sequencer or a matching engine would have it act on a corrupted command without any sign. Test
   builds overwrite each buffer given back with a fixed pattern, so that such a read fails the tests loudly. Then the
   test of many logons at once.
2. [BUG-0287](bug_list.md#bug_0287): a standby matching engine seen never to finish catching up, with nothing saying
   so.
3. [BUG-0135](bug_list.md#bug_0135): a power failure on the leading sequencer's machine while it trades alone can
   lose acknowledged orders; it needs Andrew's decision on how often the WAL is synced to disk then.
4. [BUG-0343](bug_list.md#bug_0343) with [BUG-0342](bug_list.md#bug_0342): setting a member's password is not
   authenticated at either end, and the library's TLS client does not check the server's name.

## The end of phase 12: the guarantees, the evidence, and the risks accepted

Phase 12 of restoring the design was to finish when there was an agreed set of the guarantees the venue gives,
evidence for which of them hold, and an explicit decision, recorded, about which remaining risks are accepted
([the history of restoring the design](history/recovery_plan.md), phase 12). This section is that record. An empty bug list was never the aim.

**The guarantees** are the requirements of the functional specification in `docs/book`: 201 requirements on
9 December 2026.

**The evidence.** 67 of the requirements are verified by an `ha_test.py` scenario, and one more by a TLA+ model.
`scripts/check_book_requirements.py` counts them every time the book is built. The other 133 are stated and not yet
verified, and are not to be relied on until a scenario verifies each; [BUG-0068](bug_list.md#bug_0068) is the record
of that.

**The risks accepted.** Every open entry is accepted as a known risk: the venue is
released with it, and work on it goes on as ordinary work after the recovery plan, in the order this review recommends
for its area. The table gives, for each, why the venue can be released with it.

| Entry | Why the venue can be released with it |
|---|---|
| [BUG-0068](bug_list.md#bug_0068) | It is the record of which requirements are verified, kept open on purpose; the evidence above states the position |
| [BUG-0229](bug_list.md#bug_0229) | The specification is being extended area by area; what it does not yet say is listed in `docs/book/functional_coverage_map.md` |
| [BUG-0128](bug_list.md#bug_0128) | It costs time on the reactor thread when a timer is started or cancelled; nothing is lost or wrong because of it |
| [BUG-0119](bug_list.md#bug_0119) | It can crash a component only while the component is shutting down |
| [BUG-0332](bug_list.md#bug_0332) | A few hundred orders at most in a run take over 10 ms, and none is lost |
| [BUG-0331](bug_list.md#bug_0331) | It is an experiment towards a more thorough design, not a fault in what runs |
| [BUG-0287](bug_list.md#bug_0287) | It affects a standby matching engine that asks to lead while still catching up; the leading engine goes on trading, so it is a loss of resilience, not of service |
| [BUG-0184](bug_list.md#bug_0184) | It is a test that fails about one run in five; whether the fault is in the test or the reactor is not known, and no run of the venue has shown the fault |
| [BUG-0203](bug_list.md#bug_0203) | A member refused this way can log on again at once |
| [BUG-0121](bug_list.md#bug_0121) | A quick restart of a sequencer changes which one leads; trading goes on under the other |
| [BUG-0134](bug_list.md#bug_0134) | Running without a standby is reported, though not as often as wanted; trading is not affected |
| [BUG-0135](bug_list.md#bug_0135) | It needs a power failure on the leader's machine while the leader is already running alone, two faults at once |
| [BUG-0136](bug_list.md#bug_0136) | It asks a question about recovery after the case of BUG-0135; it is not a fault in what runs |
| [BUG-0222](bug_list.md#bug_0222) | It is the operator's procedure for the same double fault as BUG-0135 |
| [BUG-0264](bug_list.md#bug_0264) | Under overload the leader runs alone for part of the time, which is a loss of resilience, not of service |
| [BUG-0356](bug_list.md#bug_0356): a component still catching up on the day's records when the trading day ends can miss the end of the day | **Investigation** | In one run on 21 December 2026 the end of the day arrived 24 seconds after it was written, and a publisher may stop after 10; none has been seen to miss it | A run in which the recorder does not hold the leading publisher up |
| [BUG-0314](bug_list.md#bug_0314) | It is a property no model checks yet; no run has shown the leading engine stop acting on commands |
| [BUG-0113](bug_list.md#bug_0113), [BUG-0048](bug_list.md#bug_0048) | The WAL grows through the day and is archived at the end of it, so its size is bounded by one day's trading. The recovery service that reclaims it during the day is decided, and is the largest piece of work after the plan |
| [BUG-0209](bug_list.md#bug_0209) | A missing scenario, possible once BUG-0048 is done |
| [BUG-0216](bug_list.md#bug_0216) | A cost of a few microseconds at the median, within the venue's measured latency |
| [BUG-0291](bug_list.md#bug_0291) | About one order in a thousand is delayed while another member is sent 100,000 reports at once; nothing is lost |
| [BUG-0281](bug_list.md#bug_0281) | The decision is made; what is missing is an alarm for an operator, and members' orders are handled by their cancel-on-disconnect instructions meanwhile |
| [BUG-0089](bug_list.md#bug_0089), [BUG-0046](bug_list.md#bug_0046), [BUG-0045](bug_list.md#bug_0045), [BUG-0059](bug_list.md#bug_0059), [BUG-0242](bug_list.md#bug_0242), [BUG-0060](bug_list.md#bug_0060), [BUG-0047](bug_list.md#bug_0047) | Each is something the venue does not yet offer, stated in the specification or the entry; none is a fault in what it does |
| [BUG-0309](bug_list.md#bug_0309) | A member's SequenceReset that moves its numbering back is ignored instead of answered with a Reject; the session is not damaged |
| [BUG-0344](bug_list.md#bug_0344) | The venue cannot amend an order yet, so an amend has no effect; the member is left without an answer, but its orders are not affected |
| [BUG-0329](bug_list.md#bug_0329) | The gateways check every field a member sends against its own limit, so nothing too long gets past them |
| [BUG-0328](bug_list.md#bug_0328) | Only the operator tools decode in Java, and only replies the venue itself sends |
| [BUG-0330](bug_list.md#bug_0330) | A test tool; the venue refuses the duplicates correctly, and a run that gives each session its own `--first-cl-ord-id` is not affected |
| [BUG-0325](bug_list.md#bug_0325) | It needs a drop copy client to change instance at the moment the publishers change leader, and a publisher leading while behind, which may not be possible |
| [BUG-0334](bug_list.md#bug_0334) | The setting has no effect, and having none is what the venue needs: no subscriber is dropped for being behind |
| [BUG-0343](bug_list.md#bug_0343) | It needs someone with access to the venue's own network. It is to be put right before a production deployment, which this release is not |
| [BUG-0342](bug_list.md#bug_0342) | No program of the venue makes an outgoing TLS connection through the library |
| [BUG-0283](bug_list.md#bug_0283) | Parts of the library are not reached by any test; the venue runs them every day |
| [BUG-0104](bug_list.md#bug_0104), [BUG-0280](bug_list.md#bug_0280), [BUG-0313](bug_list.md#bug_0313), [BUG-0245](bug_list.md#bug_0245) | Each is a question about performance or memory ordering to measure or check; none has shown a wrong result |
| [BUG-0296](bug_list.md#bug_0296), [BUG-0173](bug_list.md#bug_0173), [BUG-0267](bug_list.md#bug_0267), [BUG-0301](bug_list.md#bug_0301), [BUG-0305](bug_list.md#bug_0305), [BUG-0321](bug_list.md#bug_0321), [BUG-0311](bug_list.md#bug_0311), [BUG-0312](bug_list.md#bug_0312), [BUG-0345](bug_list.md#bug_0345), [BUG-0347](bug_list.md#bug_0347) | Each is in a test, a script, a model check or the build, not in the venue |
| [BUG-0069](bug_list.md#bug_0069) | The arbiters, the witness and the authentication services report no metrics; their state is in their logs and test events |
| [BUG-0322](bug_list.md#bug_0322) | The security matters it lists are to be decided before a production deployment, which this release is not |

## How each entry is judged

Each entry is given one of these judgements. The evidence column says what was checked, in the code or the
documents, to reach it.

| Judgement | Meaning |
|---|---|
| **Fixed** | The defect is gone, or the task is done. The entry can be closed once Andrew agrees |
| **Partly done** | Some of what the entry asks for is built; what is left is stated |
| **Breach** | The code breaks a named principle. These come first in the order of work |
| **New requirement** | The code breaks no principle, but the venue lacks something it should have. Whether and when to build it is a decision |
| **Decision needed** | The entry cannot go further until a question is answered, which is stated |
| **Investigation** | The entry asks for something to be found out, not built |
| **Test or tool** | The defect is in a test, a script or a tool, not in the venue |
| **No longer applies** | What the entry describes no longer exists in the code |
| **Defect** | A defect that breaks no principle; small, and placed in the order of work with the rest |

The entries are grouped by design area, not by number. Within an area they are listed in the order the
review recommends working on them.

## The areas

1. Leadership, leases and the arbiters (section 1)
2. The write-ahead log, its retention, the disk, and the trading day (section 2)
3. The matching engine (section 3)
4. The sequencer's handling of reports (section 4)
5. The gateways and what a member sees (section 5)
6. The framework: reactor, timers, allocators and threads (section 6)
7. Tests and tooling (section 7)
8. Operations, deployment and metrics (section 8)

## 1. Leadership, leases and the arbiters

Six entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0121](bug_list.md#bug_0121): a restarted sequencer takes longer to start than its peer's lease | **Partly done** | The record of command identifiers is built in the background (`LoggedCommandIdentifiersBuilder`). `ReplicatedWal::open` still reads the whole WAL, because the table of epochs needs every record's epoch and the check for a gap needs every record's number. So a supervised restart late in a busy day is not back within the lease, and rule 6's promise that a restarted leader keeps the lead does not hold then | The decided change, not yet designed: keep the table of epochs in a small file written when the epoch changes, and check for gaps only after the last snapshot |
| [BUG-0134](bug_list.md#bug_0134): a venue running without a standby says so too quietly | **Partly done** | The gauge `sequencer_running_alone` covers both ways of running without a standby; starting to do so is logged at Error, and the Error is repeated once a minute with how long it has lasted and how many records exist only on the leader (`ReplicatedWal.cpp`) | The dashboard's alert |
| [BUG-0135](bug_list.md#bug_0135): while the leader trades alone, a power failure can lose the last seconds of the record | **New requirement** | Nothing syncs the leader's WAL at an interval while it runs without its follower; there is no such interval in `ReplicatedWal` or `Wal` | Build it as the entry describes, on a thread of its own (principle F4), if Andrew agrees |
| [BUG-0222](bug_list.md#bug_0222): no operator procedure lets the follower lead after the old leader's machine is lost while it ran alone | **New requirement** (R-0161, R-0162) | Not built; [a_follower_behind_does_not_lead.md](availability/a_follower_behind_does_not_lead.md), section 4.4, says so | The operator's tool and the procedure for telling members, designed together |
| [BUG-0136](bug_list.md#bug_0136): whether a copy of the WAL elsewhere could recover what the leader's machine took with it | **Investigation** | The order activity recorder publishes events, not the WAL, and nothing else keeps a copy of the WAL away from the two sequencers' machines | Find out what each follower of the WAL keeps; then decide whether recovering from it is worth designing. Best done with BUG-0222 |
| [BUG-0314](bug_list.md#bug_0314): nothing checks that a leading matching engine whose follower has died goes on acting on commands | **Test or tool**, a missing model check | `FollowerBehindHA.cfg` lists invariants and no properties; the only progress property for leadership is in `EngineStallLiveHA.cfg` | A progress property in `FollowerBehindHA.tla`, under the fairness the findings already state |

**Recommended order in this area.** BUG-0121 first, because without it the rule that a restarted leader keeps the
lead fails late in a busy day. BUG-0134's alert is small. BUG-0135, and BUG-0222 with BUG-0136, are new
requirements to be placed in the order with the rest.

## 2. The write-ahead log, its retention, the disk, and the trading day

Six entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0113](bug_list.md#bug_0113): without a recovery service the WAL cannot be reclaimed during the day, and a request reaching far back is read from the whole day's WAL, delaying every other member's recovery behind it; lowered to medium on 28 November 2026, since the reads no longer hold up orders | **Decided**, its first step built | Since 23 November 2026 both reads are made by the sequencer's reading thread (`ha_test.py` scenarios 131 and 132), and `scripts/check_standards.py` permits neither on the sequencer's thread | The recovery service, with BUG-0048 |
| [BUG-0048](bug_list.md#bug_0048): nothing removes records from the WAL during the day, so it grows through the whole trading day | **Decided**, and waiting to be built | `Wal::truncate_below` is called by nothing, and nothing reclaims the WAL during the day. Of the positions retention depends on, the matching engine's position is not reported to the sequencer, and members' resends are to be served by the recovery service's own store | The recovery service built; the engine's position reported; and retention anchored to the lower of the follower's acknowledgement and the engine's checkpoint |
| [BUG-0332](bug_list.md#bug_0332): with four sessions, orders still occasionally take over 10 milliseconds, from a stall of the follower sequencer and from the leading sequencer's thread being slow to take its messages | **Investigation** | Two of eight load runs on 11 December 2026, after BUG-0175 was fixed: 216 and 13 orders over 10 ms, from different causes | Runs with both sequencers sampled and the scheduler's events recorded, to find each cause |
| [BUG-0331](bug_list.md#bug_0331): try taking writes to the WAL file off the sequencer's thread altogether | **Investigation**, an experiment Andrew asked for | The sequencer's thread writes every record into a mapped file, so the kernel's handling of that file happens on it | The experiment as the entry describes, measured against the change of BUG-0175 |
| [BUG-0264](bug_list.md#bug_0264): under overload the follower sequencer still falls behind its leader | **Investigation** | In an overload of 68,626 orders a second the leader judged its follower too far behind nine times, because its storage for orders waiting on the follower was full, and ran without it for 3,963 ms of a 26.2-second run. The leader's reactor is idle about half the time, so what holds the follower back is not known | Profile the follower in the same overload to find the stage that limits it; then keep it in step at the rate the leader sustains, or state that rate as the venue's ceiling |

**Recommended order in this area.** BUG-0113 and BUG-0048 are the recovery service, decided and to be built.
BUG-0332 and BUG-0264 are investigations to schedule, and BUG-0331 an experiment. BUG-0356 needs one run.

## 3. The matching engine

Four entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0287](bug_list.md#bug_0287): a matching engine that asks to lead while it is still catching up has been seen never to finish catching up or to follow | **Investigation**; a **Breach** of V11 if confirmed | In two runs of scenario 129 the following engine, restarted with its region damaged and its lease promises forgotten, began replaying the day, asked to lead after its lease period, gave up when its peer held the votes, and then logged nothing more about its catch-up and never followed in the 11 seconds left; in two other runs it finished within its lease period and followed | Reproduce with a longer wait, find the cause from its catch-up and lease state together, and a scenario that makes it ask to lead during its catch-up every time |
| [BUG-0209](bug_list.md#bug_0209): no scenario reaches the halt when an engine cannot account for the venue's orders | **Test or tool** | The case cannot be reached while the WAL keeps the whole day: a follower that loses its first segment file is sent every record again, and an instance running alone refuses a WAL with a gap | A scenario, possible once BUG-0048 is done |
| [BUG-0216](bug_list.md#bug_0216): sending every record to the follower engine adds about 2 microseconds at the median | **Investigation** | One run of each build was compared; the spread between runs of one build is not measured | Measure that spread first; only then decide whether to reduce it |
| [BUG-0352](bug_list.md#bug_0352): a standby engine catching up on 2 million records took nearly three minutes, much of it at 1,500 to 3,000 records a second | **Investigation** | One run, on 21 Dec 2026; the Quill log was written over, so only the progress figures remain | Make the run again, and find what the catch-up waits on in its slow part |

**Recommended order in this area.** BUG-0287 first: a standby that may never become able to take over matters more than
the rest. BUG-0209
waits on BUG-0048. BUG-0216 and BUG-0352 are measurements.

## 4. The sequencer's handling of reports

Two entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0291](bug_list.md#bug_0291): while the reading thread sends a member 100,000 reports, about one order in a thousand from another member waits about 100 ms | **Investigation** | Scenario 132, 23 November 2026: median 95 microseconds, 99.9th percentile 93 to 96 ms, while 100,000 reports were sent in about 400 ms | The delay attributed by measurement, stage by stage |
| [BUG-0354](bug_list.md#bug_0354): looking in the WAL for the report answering a command sent again can read past the last committed record, on the sequencer's thread | **Defect that breaks no principle** | Found by reading the code; the case is a command sent again soon after a restart or a change of leader, with no report yet | Stop the loop at the last record it may read, with a test that counts the reads |


## 5. The gateways and what a member sees

Eleven entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0203](bug_list.md#bug_0203): the order gateways sometimes refuse a logon as an impostor when two are under way together | **Investigation**, cause found | Seen again on 11 December 2026; the FIX and binary gateways read fields of a logon's messages from a buffer they had already released, which the reactor may be reusing; changed to read them first | First of the work agreed on 22 December 2026: every place a buffer is given back, in every component, checked for later reads; test builds to overwrite each buffer given back; then a test of many simultaneous logons while another session sends orders |
| [BUG-0359](bug_list.md#bug_0359): when two gateways log members on at the same moment, the authentication service can confuse their exchanges and refuse genuine members | **Defect that breaks no principle** | Found on 22 December 2026 by scenario 164, written for BUG-0203: the authentication service keeps each exchange under the request number alone, and each gateway numbers its requests with its own connection numbers, so two gateways' requests can share a number | The exchanges kept under the connection and the request number together; scenario 164 then passing |
| [BUG-0281](bug_list.md#bug_0281): no alarm tells an operator when every instance of one protocol's gateway is down; the alarm is designed and not built | **New requirement**, the main decision made | The sequencer starts each session's cancel-on-disconnect grace period when its gateway is lost, whatever the cause, and cancels the session's day orders when it runs out ([gateway_ha.md](availability/gateway_ha.md)) | The grace period runs whatever the cause (decided 22 November 2026). Left: how the venue detects that no gateway has come back, whether it halts or alerts an operator, and scenarios. It depends on BUG-0046 |
| [BUG-0089](bug_list.md#bug_0089): a member cannot ask the venue what it is holding | **New requirement** (R-0002) | There are no order status or mass status messages in the dictionary or the code | Order status and mass status requests, answered from the book |
| [BUG-0046](bug_list.md#bug_0046): the binary gateway has no recovery of reports in flight | **New requirement** | The binary protocol has no resend | A recovery for the binary protocol, designed with the recovery service of BUG-0113 |
| [BUG-0045](bug_list.md#bug_0045): a member has no defined way to discover that its gateway instance is down | **New requirement**, an open design question | Nothing in the member documentation says what a member should do | A statement of what a member should do, in the member documentation |
| [BUG-0059](bug_list.md#bug_0059): no defence against a member reconnecting in a loop | **New requirement** | The entry sets out the graduated answer; nothing of it is built | Place in the order of work |
| [BUG-0309](bug_list.md#bug_0309): the FIX gateway ignores a member's SequenceReset that would move its numbering back, instead of answering it with a Reject | **Defect that breaks no principle** | The gateway logs a warning and sends nothing; FIXT.1.1 asks for a session-level Reject | A general session-level Reject, and a ninth rule in scenario 41 |
| [BUG-0344](bug_list.md#bug_0344): the FIX gateway sends no answer to a request to amend an order, or to any other message type it does not support | **Defect that breaks no principle** | Seen on 17 December 2026: the gateway logs "ignoring MsgType='G'" and sends nothing; FIX asks for a `BusinessMessageReject` with reason 3, unsupported message type | Send that reject from the branch that ignores the message, and a unit test |
| [BUG-0242](bug_list.md#bug_0242): the venue has no list of the instruments it trades | **New requirement**, needing its own design | Any Symbol up to `fix_order_limits::max_symbol_length`, 35 characters, is accepted; nothing reads SecurityID (48) or SecurityIDSource (22) | A design, discussed with Andrew first: where the list comes from, what identifies an instrument on an order, how the list changes during a day, what options on futures need, and whether one instrument can be halted |
| [BUG-0325](bug_list.md#bug_0325): a drop copy client that moves to the other instance while the publishers change leader may be sent some reports again unmarked | **Investigation** | By reasoning: the boundary is the leading publisher's newest record when it accepts the subscription; whether a publisher can lead holding fewer records than its peer is not known | Find out whether a publisher can lead while behind; close the entry if not, and if so make the boundary cover what the other publisher held |

**Recommended order in this area.** BUG-0281 waits on Andrew's decision. BUG-0203 has its cause found and changed, and needs a test of many simultaneous logons. The new requirements are placed
with the rest.

## 6. The framework: reactor, timers, allocators and threads

Ten entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0329](bug_list.md#bug_0329): a message definition cannot say how long a list or a string may be, so each program that reads a message checks lengths itself | **Decision needed from Andrew** | Left when BUG-0327 was closed on 10 December 2026; the order gateways check each field against `fix_common::OrderFieldLimits` | Decide whether a definition may declare a largest length, and if so, how declared limits sit beside the gateways' configured ones |
| [BUG-0328](bug_list.md#bug_0328): the Java decoders make an array as long as whatever count a message says, before reading any entry | **Defect that breaks no principle** | By reading the Java generator; only the operator tools decode in Java, and only replies the venue sends | Refuse a count the bytes left could not hold before making the array, and a test with random input |
| [BUG-0330](bug_list.md#bug_0330): `fix_load_client.py` reuses ClOrdIDs when a session runs again within a few minutes, and reports PASS when the venue refuses them as duplicates | **Test or tool** | Shown on 11 December 2026: 520,000 of 4,000,000 orders refused as duplicates, verdict PASS | ClOrdIDs that cannot repeat within a trading day, and a verdict that reports refusals |
| [BUG-0283](bug_list.md#bug_0283): parts of the framework library that the venue runs every day are not reached by any test | **Partly done** | Groups 1 to 3 have tests, each made to fail by breaking the code it tests; the coverage baseline records 11,292 of 12,811 lines run | Group 1's reading of `/sys`, which needs a made-up `/sys` tree; then groups 4 and 5, the failures that change what the venue does |
| [BUG-0128](bug_list.md#bug_0128): every timer start creates a timer and every cancel destroys one, with a lock and system calls on the reactor thread | **Breach** of F2 and F3 | `Reactor` takes `timer_registry_mutex_`, and there is no way to create a timer apart from starting it | Timers created once and armed and disarmed afterwards; the design the entry asks for |
| [BUG-0119](bug_list.md#bug_0119): a thread still in a handler when its reactor shuts down uses the destroyed reactor | **Breach** of F8, shutdown is deterministic | Shutdown does not wait for a thread still in a handler, nor refuse to destroy the reactor while one may still run | Decide whether a reactor may ever be destroyed while one of its threads may still run, and make shutdown wait or refuse accordingly |
| [BUG-0184](bug_list.md#bug_0184): a paused connection sometimes went on delivering | **Investigation**, a **Breach** if the fault is in the reactor | The test fails about one run in four of the coverage build, as the entry records | Find whether pausing fails or the test's timing does, under load |
| [BUG-0104](bug_list.md#bug_0104): a connection whose reads were paused can stay stalled after they resume | **Investigation** | The kernel's rule for this case is not established | As the entry describes; best done with BUG-0184 |
| [BUG-0280](bug_list.md#bug_0280): huge pages are not used for the large tables the order path reads at random, and the allocators' huge-page path has never run on the development machine | **Investigation** | The development machine has no huge pages reserved, so `FixedSizeMemoryPool`'s `MAP_HUGETLB` path always falls back to ordinary pages there; no measurement shows misses in the cache of address translations to be a real share of the order path's time | Measure those misses under `perf stat` through a load run first; only if they matter, huge pages for the large tables; and the huge-page path exercised by a test on a machine with huge pages reserved |
| [BUG-0313](bug_list.md#bug_0313): the free list's 16-byte read of its head assumes an order of memory writes that no checker has checked | **Investigation** | `docs/framework/tla/findings.md` says the models assume one order of writes and names GenMC as the checker for C++ atomics | Run GenMC on the free list's code and record the result |

**Recommended order in this area.** BUG-0128 first, the remaining lock on a path an order can take,
needing a design agreed before code. BUG-0119 with the shutdown sequence.
BUG-0184 and BUG-0104 together. BUG-0283's remaining groups by its own rule, testing the failures that change
what the venue does rather than every log line. BUG-0280 is a measurement.

## 7. Tests and tooling

Twelve entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0296](bug_list.md#bug_0296): a test of the administration service's subscriber to the technical events sometimes times out waiting for the publisher that leads | **Investigation** | Once in one full `mvn verify` on 29 November 2026; five runs of the test on its own passed | Run it in a loop under load, with the subscriber's connections logged |
| [BUG-0173](bug_list.md#bug_0173): no scenario withholds a record during a real catch-up | **Test or tool**, a missing scenario | No scenario does it | As the entry describes |
| [BUG-0267](bug_list.md#bug_0267): `ha_test.py` is one script of 15,000 lines | **Test or tool** | The script has 17,570 lines, and its checks are in one function; every pylint message it gives is on the list of exceptions, as this entry's | A package, `scripts/ha_test/`, with the machinery every scenario shares in one module and each group of scenarios in its own, with the same command line and the same results for every scenario |
| [BUG-0301](bug_list.md#bug_0301): sixteen functions in the other scripts are long enough to be better split | **Test or tool** | Each is on the list of pylint exceptions with the reason "To be split under BUG-0301"; most are a script's `main`, of 100 to 400 lines | Split each into a function for each of its steps, taking its entries off the list |
| [BUG-0305](bug_list.md#bug_0305): whether CMake can run clang-tidy on each file as it is built, in place of `sca.py` | **Investigation** | Andrew's experiments show CMake running clang-tidy on each file, in parallel | Compare its findings, time and output with `ct.sh`'s; keep `sca.py` until then |
| [BUG-0068](bug_list.md#bug_0068): the specification states behaviour that almost nothing tests | **Investigation**, a record of coverage | `scripts/check_book_requirements.py` reports the figures on every build | Kept open as the record of coverage; worked with BUG-0229 |
| [BUG-0229](bug_list.md#bug_0229): the functional specification has not been checked against the code | **Decision needed**: Andrew has left it for now | Recorded so as not to be forgotten | When to audit the specification, and to specify the ordinary order lifecycle |
| [BUG-0321](bug_list.md#bug_0321): a Debug build stages into `installed/`, replacing the release programs the venue is run from | **Test or tool** | `flavour_suffix()` in `scripts/build.py` gives each instrumented build its own staging directory and has no Debug flavour | Debug added to the flavours |
| [BUG-0311](bug_list.md#bug_0311): the build reruns only the model configurations that must fail, not the ones that must pass | **Test or tool** | The install step runs `tla_trace_pages.py`, which reruns the counterexamples only; nothing in the build calls `check_pool_free_list_tla.py` | Run the committed passing configurations where the counterexamples are rerun, and give them a requirement of their own |
| [BUG-0312](bug_list.md#bug_0312): the long run of the lease model that matches the code is not repeated on any schedule | **Test or tool** | Section 4.2 of `docs/availability/tla/findings.md`: 413,573,651 states in about 47 minutes, run once | A scheduled run at the committed configuration, recording the fingerprint function |
| [BUG-0345](bug_list.md#bug_0345): five unit test files write their files to /tmp, through GoogleTest's temporary directory | **Test or tool** | `testing::TempDir()` returns `/tmp/` when `TEST_TMPDIR` is not set, and nothing sets it; `FixCaptureTest` logs `/tmp/fix_capture_test.bin` on every build | A directory of each test's own under the directory it is run from, made with `mkdtemp` |
| [BUG-0347](bug_list.md#bug_0347): a unit test of the build of logged command identifiers can fail when the WAL's helper thread makes again a segment the test deleted | **Test or tool** | Failed once in the developer loop on 17 Dec 2026, and not since; the test now closes the WAL before it checks which segments are gone | No recurrence in the coming weeks, then closed |

**Recommended order in this area.** BUG-0267 is a large change with no effect on what is tested, best done
when the suite is not otherwise being changed. BUG-0301 changes only developer tools, and can be done a function at
a time.

## 8. Operations, deployment and metrics

Ten entries.

| Entry | Judgement | Evidence | What is left |
|---|---|---|---|
| [BUG-0069](bug_list.md#bug_0069): the arbiters, the witness and the authentication services report no metrics of their own | **Partly done** | The sequencer registers its metrics, among them `sequencer_running_alone` and the measures of a slow disk. The arbiter, the witness and the authentication service register none of their own | Metrics for the arbiters (which is active, leases granted and refused, statements held) and the witness |
| [BUG-0060](bug_list.md#bug_0060): microbursts are not measured | **New requirement** | Nothing measures them | Place in the order of work |
| [BUG-0245](bug_list.md#bug_0245): in one trading-day run the 99th percentile of the first two phases was higher than in the runs before it | **Investigation** | One run only: 326 and 384 microseconds against 238 to 250 in three earlier runs | A second run, to see whether it repeats |
| [BUG-0322](bug_list.md#bug_0322): what the venue does about certificates, secrets, outages of the authentication service and administrators' rights is not decided | **Decision needed** | The security chapter specifies authentication only; its section "Matters not yet decided" lists the five questions | Andrew's answer to each, then requirements in the security chapter |
| [BUG-0047](bug_list.md#bug_0047): disaster recovery is not modelled | **New requirement**, deliberately deferred | Not designed | Nothing until Andrew says |
| [BUG-0343](bug_list.md#bug_0343): the administration service and the authentication service do not check who they are talking to when a member's password is set | **Defect** | `PduChannel.connectTls` accepts every certificate, and the authentication service's configuration asks for none | Certificates checked by both sides, as on the operator's connection to the sequencers |
| [BUG-0342](bug_list.md#bug_0342): an outgoing TLS connection made by the library does not check that the certificate names the server | **Defect** | `TlsContext::create_client` turns on the check of the signature, and nothing gives OpenSSL the host name | Give OpenSSL the configured host, and test it with a certificate that names another |
| [BUG-0334](bug_list.md#bug_0334): the matching engine publisher requires a limit on how far behind a subscriber may fall, and ignores it | **Defect** | The configuration loader reads `default_max_lag_records`; the publisher's thread makes each `TopicPublisher` with 0, which means no limit | Remove the setting from the loader, the configuration and both configuration files |
| [BUG-0353](bug_list.md#bug_0353): memory-heavy work on the development machine's other cores, such as Kafka's and the order viewer's, slows every stage of the order path | **Investigation** | Eighteen alternating runs in measurement mode, 21 Dec 2026: the recorder and Kafka add 2 to 4 µs at the median, the order viewer in its first seconds about 4 more; two loops copying memory on the efficiency cores add 14 µs with no recorder at all | The same comparison on a machine like the production ones, with Kafka on machines of its own |
| [BUG-0355](bug_list.md#bug_0355): the order viewer copies the whole of an order's fields and steps for every event of it | **Defect that breaks no principle** | Its threads' processor time over two batches of 10,000 orders: about a fifth of a core once started, most of it the main thread and the garbage collector; one reader for each writer schema took the main thread from 100 to 77 microseconds an event | A profile, then add to an order in place |

**Recommended order in this area.** BUG-0069's remainder first. BUG-0266 is small now that the subscription
exists. BUG-0245 needs one run. BUG-0353 needs a machine like the production ones; BUG-0355 is small.
