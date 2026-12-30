# WAL and High Availability {#wal_and_ha}

This document is the overview of how the venue keeps trading when a process or a machine fails. It
says, for each component, what is duplicated, how the duplicate takes over, and what a member sees.
The detail lives in the documents it links to:

| Subject | Document |
|---|---|
| Which instance of a pair leads, and why two never lead at once | [Majority leases](majority_leases.md) |
| The write-ahead log itself: format, segments, replay | [Write-Ahead Log](../durability/wal.md) |
| How the matching engine's open orders survive a restart | [Open-order checkpoint](../durability/open_order_checkpoint.md) |
| How a member keeps trading when a gateway dies | [Gateway High Availability](gateway_ha.md) |
| What the venue does when no matching engine is running | [Order acceptance](order_acceptance.md) |
| A process that dies and is restarted on the same machine | [Process death](process_death.md) |

---

## Design philosophy

The sequencer's write-ahead log is the venue's record of what happened. Every order is written to it
before anything acts on it, and everything downstream of it -- the matching engine's book, the
execution reports, what a gateway sends a member -- can be rebuilt from it. Two questions are kept
apart: which instance may write the log, which is the leadership protocol, and what the log already
holds, which no leadership change can alter. A follower learns what has been committed by receiving
the records, never by inferring it.

---

## HA is component-specific {#ha_component_specific}

There is no single mechanism. Each component's failure model is different, so each uses only the
pieces it needs.

| Component | How it is duplicated | Who decides who leads | Uses the write-ahead log | What a member sees on failover |
|---|---|---|---|---|
| **Sequencer** | A pair: leader and follower | A majority of three voters: the two sequencers and the active arbiter | Yes: the leader writes it, the follower receives every record | A pause of a few seconds. Orders sent during it are answered: each gateway keeps every command until it is answered and sends the unanswered ones again to the new leader ([Commands during a change of leader](commands_during_a_change_of_leader.md)) |
| **Matching engine** | A pair: leader and follower, each applying every command from the sequencer's log to its own book | A majority of three voters, as for the sequencer | It has no log of its own; both instances apply the sequencer's | A pause. Resting orders are kept (below) |
| **Matching engine publisher** | A pair, as for the sequencer | A majority of three voters | It reads the sequencer's log | A subscriber reconnects and asks for records from the sequence number it had reached |
| **Arbiters** | Two arbiters and a witness | A majority of the two arbiters and the witness | No | None: arbiters are not on the order path |
| **Order gateways** | Two instances of each protocol; a member may log on to either | Nobody: the member chooses which instance to connect to | No | The member reconnects to the other instance |
| **Authentication service** | Two instances, both serving | Nobody: the gateway uses whichever answers | No: the database is the record | None for a session already logged on |

Three things follow from the table:

- **Only the pairs elect a leader**: the sequencers, the matching engines, the publishers, and the
  two arbiters between themselves. They hold state with a single writer, so the hand-over must leave
  exactly one writer at every moment.
- **Only the sequencer writes the log**, and only the sequencers, the matching engines and the
  publishers read it. A gateway keeps the open orders of its own sessions and nothing more; the
  authentication service's state is in the database.
- **What a member sees differs by component**: a short pause for a sequencer or matching engine, a
  reconnection for a gateway, nothing for an authentication service or an arbiter.

### Glossary

Two pairs of words with separate meanings. They apply only to the components that elect a leader.

| Word | Meaning |
|---|---|
| **primary** | The instance configured with the lower `instance_id`. Fixed at deployment. It starts first and so normally leads, but nothing else depends on it. |
| **secondary** | The instance configured with the higher `instance_id`. |
| **leader** | The instance that currently holds a majority lease. Either instance can be the leader. Everything a leader does on the order path depends on the lease, never on being the primary. |
| **follower** | The other instance. It receives the leader's state and sends nothing on the order path. |
| **active / standby** | Not used, because they are read as either of the pairs above. Between the two arbiters, the one that votes is called *active* and the other *passive*. |

---

## Write-ahead log

The log's format, its segments, the single-writer rule and replay are described in
[Write-Ahead Log](../durability/wal.md). This section covers what the sequencer's pair adds.

### Two levels of commit

"Committed" means two different things, and both are needed before a member is told anything.

| Level | What makes it so | What it releases |
|---|---|---|
| **Written on the leader** | The record has been appended to the leading sequencer's log | Nothing yet: the command is held back |
| **Held on both machines** | The following sequencer has received the record, written it to its own log, and acknowledged it (`WalAck`) | The command is sent on to the matching engine, and the reports that depend on it to the member's gateway |

The leader holds back each command from the matching engine until the follower has acknowledged its
record: the library's replicated WAL (`ReplicatedWal`) commits the record once the follower has
acknowledged it, and the sequencer holds the command until then (`OrderRelease`). So the matching engine
never acts on, and a member is never told about, an order that only one machine holds: if the leader's
machine died, the follower would still have every order the engine had acted on, and would take over
with it (principle V5 in [design_principles.md](../design_principles.md)). The one exception is a
leader trading without a follower, below, which first records that its follower may not take over.

This gives durability on two machines without the cost of a quorum vote of the kind Raft uses. There
is exactly one follower, and records reach it as a stream over a single connection, so there is no
vote to collect: one acknowledgement is the whole of the agreement.

**There is no `fsync` for each record.** Forcing every record to disk would add tens to hundreds of
microseconds to every order, and it is not what makes a record safe here. A record is safe because
it is held on two machines; the copy on disk is written by the operating system's page cache in the
background, and when segments are created and filled. Losing both machines at the same instant is
the case this does not cover, and it is the case disaster recovery to a second site is for (not
designed; see the open questions below).

**While the leader trades without its follower, the WAL is synced once a second.** Then the records the
follower lacks are on the leader's machine only, and the page cache may hold up to about 30 seconds of them
that are not yet on disk. So for as long as the leader commits records without waiting for its follower, the
times the gauge `sequencer_running_alone` reads 1, the WAL's helper thread syncs the WAL to disk once a second
(`[wal] sync_interval_while_without_follower_milliseconds`, 1000 by default), and a power failure loses at most
about the last second of records. Each sync covers every segment from the oldest not yet known to be on disk
to the one being written, and the WAL's directory when a segment has been begun, and nothing else on the file
system. The thread that handles orders never waits for it. The syncing stops when the follower is waited for
again. The counter `sequencer_wal_syncs_without_follower_total` counts the syncs, and the once-a-minute report
of trading without a standby gives the slowest. A machine lost for good, rather than one that loses power, is
not covered ([BUG-0136](../bug_list.md#bug_0136)).

### Replication

The leader streams every record to the follower over a connection used for nothing else, separate
from the connections that carry orders and reports. The follower appends each record to its own log,
on its own machine and its own disk, and acknowledges it. The two logs are identical, record for
record, because the follower's log is written only from this stream.

A follower learns what has been committed by receiving the records. It never infers a commit from
timing or from the leader's silence. Its part is passive: it receives, it acknowledges, and it sends
nothing on the order path -- not to the matching engine, and not to any gateway.

Each gateway sends every order to both sequencers, and the matching engine sends every report to
both. Only the leader acts on them. The follower discards the commands it is sent directly, because
its log must match its leader's exactly. An order sent in the seconds after the leader has died and
before the follower takes over is not lost: the gateway keeps every command until it is answered and
sends the unanswered ones again to the new leader, which sequences only those its log does not hold
([Commands during a change of leader](commands_during_a_change_of_leader.md)).

**A follower that falls behind or stops does not stop trading.** When no follower is connected, or the
follower has fallen behind (the leader's storage for commands waiting on it is full, or no
acknowledgement has arrived for 100 ms while commands were waiting), the leader trades alone: it first
records, with another voter, that its follower may not take over, and then sends commands to the
matching engine without waiting. When the follower holds everything again, the leader goes back to
waiting for it. A fault in the standby is a loss of resilience, not a loss of service (principle V11);
[A follower that is behind must not lead](a_follower_behind_does_not_lead.md) has the design.

**One slow connection does not hold up the others.** Every send is non-blocking, and each connection
keeps its own partly sent message while the peer cannot take more. A matching engine or gateway that
stops reading delays only the messages addressed to it.

### Snapshots and reclaiming disk

The sequencer records where its log has reached every thirty seconds (`Wal::take_snapshot`): the last
sequence number, the number of records and the position of the end of the log, in a 48-byte file. It
holds no other state, and taking it deletes nothing. The log is never trimmed: it is
kept whole for the whole trading day, and `Wal::truncate_below`, which deletes segments below a given
sequence number, is not used by the venue. Every trading day starts with an empty log (principle V12),
so the log holds one day, and the disk is sized to hold it. This is a decision, taken on 25 December
2026; the reasons are in [wal.md](../durability/wal.md), "Retention and truncation", and in the
[roadmap's decision log](../roadmap.md).

### When something is wrong with the log

| Situation | What happens |
|---|---|
| The last record is incomplete | Replay stops before it: it was never committed |
| A record in the middle is damaged | The reader refuses to read past it and names the file and the byte, so a sequencer opening the log stops rather than lose the records after the damage. A record that is damaged with nothing valid after it is the incomplete last record above ([BUG-0106](../bug_list.md#bug_0106), fixed) |
| The disk is full | Segments are written out in full when created, so the failure comes when a new segment cannot be written: the writer raises an exception |

---

## The leader-follower design

The sequencer, the matching engine and the matching engine publisher each run as **a pair of
instances**, and so do the arbiters. Every pair follows the same leader-follower design.

### Two instances, two configured identities

Each instance of a pair is configured with an identity that never changes:

- the **primary**, `instance_id` 1, for example `sequencer_primary`;
- the **secondary**, `instance_id` 2, for example `sequencer_secondary`.

Normally they run on different machines. The identity says which instance is which, nothing more.

### Two runtime roles

At any moment, **one instance holds the leader role and the other holds the follower role**:

- **The leader does the component's work.** The leading sequencer numbers every command, writes it to
  the log, sends it to the matching engine and routes every report back to its member. The leading
  matching engine keeps the book and answers every order and cancel. The leading publisher publishes
  the topics. The active arbiter votes.
- **The follower keeps itself ready to take over, and does nothing on the order path.** The following
  sequencer receives every record of the leader's log and writes it to its own. The following
  matching engine is sent every committed command from the sequencer's log and applies it to its own
  book, as the leader does. Neither sends anything to a matching engine, a gateway or a member.

Either instance can hold either role. The primary is the one that normally leads, but **being the
primary does not make an instance the leader**: after a failover the secondary leads, and it goes on
leading until it fails in its turn. Every action a leader takes depends on its role at that moment,
never on whether it is the primary.

### The life of a pair

**Both start together from nothing.** Each asks the other two voters -- its peer and the active
arbiter -- to let it lead. The secondary waits one renewal interval longer than the primary before
asking, so the primary normally asks first, is granted, and adopts the leader role. The secondary,
having granted the primary its vote, adopts the follower role. Each logs the change: the
sequencer, the publisher and the arbiter log `role transition unknown -> leader` on one instance and
`unknown -> follower` on the other; the matching engine logs `adopting LEADER role`.

**Normal running.** The leader renews its lease with both other voters every second. The follower
grants each renewal; those renewals also tell the follower that the leader is alive. The follower
receives the leader's state, as above, and waits.

**The leader dies.** The follower stops receiving renewals. Its own promise to the leader runs out
after one lease period, and so does the arbiter's. The follower then asks to lead, the arbiter grants
it, and the follower adopts the leader role at the next epoch (`role transition follower -> leader`).
A sequencer that takes over in this way already holds the whole log, because it received every
record; a matching engine that takes over catches up with the sequencer before it acts.

**The old leader comes back.** It finds its peer leading. Its request to lead is refused, by its peer,
which votes for itself, and by the arbiter, which has promised its vote to the peer. It then grants
its peer's renewals, and adopts the follower role. **Leadership does not move back to the primary on
its own**; returning it is an operational choice.

**The leader's process dies and its supervisor restarts it within the lease period.** It reads back
the promises its peer and the arbiter made to it, which it wrote to disk, asks to lead again at once,
and is granted. It keeps the leader role, and the follower never takes over
([Process death](process_death.md)).

### How an instance learns its peer's role

The two instances of a pair do not tell each other their roles. The lease messages carry the
decision: a voter's grant to one instance, and the leader's renewals, are what the roles rest on. An
instance that grants its peer's request to lead takes the follower role; one that is granted a
majority takes the leader role.

### Where the design differs between components

- **Sequencer**: the follower's log is identical to the leader's, record for record.
- **Matching engine**: the follower builds its own book by applying every command in the sequencer's
  log, and catches up with the log before it acts as leader. It keeps every resting order on taking
  over.
- **Matching engine publisher**: it keeps no record of its promises, so a restarted publisher always
  waits one lease period before voting or asking to lead.
- **Arbiters**: the leader is called *active* and the follower *passive*, and their third voter is
  the witness rather than an arbiter.

---

## How the leader is chosen and kept out when deposed

The full design, its rules, the failure table and the model checking are in
[Majority leases](majority_leases.md). In outline:

- **An instance leads only while a majority of three voters agrees**: itself, its peer, and the
  third voter, which for a component pair is the active arbiter. The agreement is a lease that lasts
  three seconds and is renewed every second. Its own vote plus one other is a majority.
- **Each voter promises its vote to one instance at a time.** A component instance writes the
  promise to disk before it grants it, so a restarted process keeps its promises.
- **A leader whose lease runs out stops acting at once**: it sends nothing more on the order path
  until it holds a lease again. This is what keeps a deposed or cut-off leader out. It does not need
  to be told: its own lease, timed on its own clock, ends before any voter's promise does.
- **Losing every arbiter does not stop trading**: the leader renews with its peer alone. Trading halts
  only if the arbiters and the leader fail together, because the follower cannot then tell a dead
  leader from its own isolation.

**The epoch.** Each leadership generation has an epoch number, which also records which instance
leads in it, so no two instances ever lead at the same epoch. Voters never grant an epoch below the
highest they have granted, and an instance that learns of a higher epoch than its own stops leading.
The epoch travels on the lease messages and on the matching engine's announcement of its role; it is
not on orders or reports.

**What stops a deposed leader's messages being acted on**, besides its own lease ending:

- a follower sequencer forwards nothing to the matching engine and no report to a gateway;
- a matching engine that holds no lease discards every order it is sent;
- the sequencer sends orders only to the matching engine that announced it leads, and refuses an
  announcement whose epoch is older than one it has accepted.

### STONITH was considered and rejected

Power fencing -- "shoot the other node in the head", STONITH -- removes a suspect node by force
before its peer takes over: through a managed power supply, the machine's management controller
(IPMI, iLO, DRAC), or a reservation on shared storage. It guarantees that the old leader is gone.
It was evaluated and is not used, for three reasons:

- **It is a property of the deployment, not of the software.** It needs an out-of-band management
  network, hardware that can power-cycle a peer, and credentials to do so. A developer's machine has
  none of these, and the venue must run the same way there as on production hosts, so a fencing
  path would be one that is never exercised where it is written and tested.
- **It is not needed for safety.** A majority of three voters, with leases, already keeps two
  leaders from acting at once: a leader cut off from its peer and the arbiters stops when its lease
  runs out, before any voter can grant the lead to anyone else. Two nodes without fencing or a third
  voter would be unsafe; with a third voter they are not.
- **It adds operational weight** of the kind production clustering software such as Pacemaker
  exists to manage, out of proportion to a venue whose pairs already resolve leadership between
  themselves.

**What it costs not to have it.** A node that has lost its lease keeps running as a process. It
cannot act as leader, because it stops sending on the order path and nothing it sends is acted on,
but it may hold its connections and memory until someone stops it. The decision and the discussion
behind it are in the [decision record](design_notes.md#ha_no_stonith).

---

## Sequencer HA

### Where the routing state lives

The sequencer routes each execution report back to the gateway session that placed the order. The
key is the session's identity -- its comp id and protocol -- carried on the order's envelope with the
gateway's protocol and instance and the session's connection. A member that reconnects, to the same
gateway instance or to its backup, announces where it now is (`SessionBound`), and reports for
orders it placed earlier follow it. [Session binding](session_binding.md) has the detail.

### Connections

Each gateway and each matching engine holds connections to both sequencers, and sends to both. Only
the leader acts on what it receives. A gateway does not need to know which sequencer leads, and a
change of leader needs no reconnection.

### Segments and failover time

Each log segment is written out in full when it is created, so appending a record never allocates a
disk block, and a helper thread prepares the next segment before the current one fills. In a failover
the follower's log is already in memory, and taking over costs the lease rules' timing: about five
and a half seconds in `ha_test.py` scenario 1, including the new leader's first orders.

---

## Matching engine HA

### What the follower holds

The follower engine follows the sequencer's log: it is sent every committed record, applies every
command as the leader does, and keeps the reports it produces until the log holds the leader's
([Both matching engines apply the WAL](both_engines_apply_the_wal.md)). So its book is the
leader's after the same record. Each engine also writes its open orders into a memory-mapped region as it accepts them
and reads it back when it starts ([Open-order checkpoint](../durability/open_order_checkpoint.md)), so
an engine that restarts has its own record of what it held.

### Catching up before acting

An engine that takes the lead, or starts, does nothing on the order path until it has caught up with
the sequencer's log. It tells the sequencer the last sequence number its book reflects
(`WalFollowRequest`). The leading sequencer says it is starting to answer (`WalFollowStarted`), sends it
every record after that one, and then says how many it sent and the last sequence number
(`WalFollowCaughtUp`); a sequencer that does not lead declines
(`WalFollowDeclined`) and tells the engine when it takes the lead (`WalLeaderChanged`), so that the engine
asks again at once. The engine applies each record, and checks that
it has received every record the sequencer said it sent, before it acts (R-0101). If any is missing, it
stops with a failure status and marks its order book region unusable, so that, started again, it rebuilds
its book from the first record of the day. Asking again would not bring the missing record: the engine is
told how many records were sent and not which one it lacks, and its book already holds commands that came
after it. Each report it sends while catching up is
marked as a possible repeat, because an earlier engine may already have sent the same report (R-0122).

**Why the order matters.** A follower may lack the last few records still on their way to it when the
leader dies. Catching up before it acts gives it every record that reached the sequencer's log, so its
book agrees with the log, and any order still on it is genuinely open. It is also when the follower
learns which of its kept reports the log lacks, and sends them. The price is time: nothing on the
order path happens until the catch-up is complete.

If a sequencer and the matching engine fail at the same time, the engine's catch-up waits for the
sequencers to settle on a leader, because only a leading sequencer answers a catch-up.

### What happens to resting orders on promotion

The promoted engine keeps them. It followed the log, so its book is the one the members were told of,
and an order still on it is genuinely outstanding (R-0073). An engine that *starts* keeps the orders
it recovered from its region in the same way (R-0018). Where the region is damaged or was written by
a different build, the engine establishes the open orders from the sequencer's record, from its first
record, which is the first command of the trading day because the WAL is never trimmed. The engine
keeps the book it rebuilt and carries on, cancelling nothing (R-0102, R-0123). An engine sent a WAL
that starts later says at Critical that the sequencer has lost records of the day, and stops.

### Orders sent while no matching engine is running

There are moments with no matching engine to send orders to: after the leading engine dies and before
its follower takes over, or while every engine is down. What happens to the orders gateways send in
those moments:

1. **The leading sequencer writes every order to its log before it checks for a matching engine.**
   Writing is unconditional for the leader; only sending the order on depends on an engine being
   there.
2. **With no engine leading, the sequencer holds the order** rather than dropping it, and logs that
   it is holding orders. The order is already in the log. No engine is sent it, not even one that
   follows the WAL ([voided_commands.md](voided_commands.md), section 5.1).
3. **The engine that next leads is caught up to the position released, which is before the first held
   order, and is then sent the held orders live**, in order.
4. **The member is answered then**: the execution report for an order sent during the gap arrives
   late, as the first report of the order, when the engine leads, and the order is on the book.
   Nothing is silently lost. Once no engine has led for `[recovery] orders_held_at_most_seconds`, 5
   seconds, the gateways refuse new orders ([order_acceptance.md](order_acceptance.md)).

The orders on the caught-up book are kept, as above.

**If the outage lasts longer than any failover plausibly takes**, the sequencer stops accepting
orders, and tells the gateways so (`OrderAcceptance`). The gateways then refuse new orders and cancels
with a reply, so members are not left holding orders the venue cannot act on. Acceptance resumes on
its own when an engine returns. [Order acceptance](order_acceptance.md) has the thresholds and the
reasoning.

## Order gateways

A member's session is a connection to one gateway process, so when the process dies the member must
reconnect. Each protocol runs two instances, and a member may log on to either. When a member's connection drops, the gateway keeps its resting orders for a grace period
configured per comp id, and a member that logs on again within it -- to either instance -- keeps them
and can cancel them. [Gateway High Availability](gateway_ha.md) has the detail, including what a FIX
member can and cannot recover by resending.

---

## Authentication service HA {#ha_auth_service}

Two instances, `a` and `b`, both run and both serve. Neither leads. They reflect state they do not
write: the admin service writes each credential change to the database and sends it to both
instances (`SetCredentialRequest`, `RemoveCredentialRequest`, `RestoreCredentialRequest`), and each
instance loads the full set from the database export when it starts. The two never diverge, so
there is nothing to elect.

A gateway holds a connection to both and tries one first. When that instance dies, the gateway
authenticates the next logon with the other. A session already logged on is unaffected, because it
does not authenticate again. `ha_test.py` scenario 17 kills instance `a` and logs a member on through
`b`.

An instance that stops answering without its connection closing, because its process hangs or its
machine disappears, is found by the heartbeat the gateway sends on each connection: if nothing
arrives for three heartbeat intervals, the gateway closes the connection and logs on through the
other instance until the first answers again. `ha_test.py` scenario 110 stops instance `a` with
SIGSTOP and logs a member on through `b`. See
[Authentication Service → Keeping the connection open](../venue/authentication_service.md#authentication_heartbeat).

---

## Arbiters

### What they do

The arbiters are the third voter for each component pair: the sequencers, the matching engines and
the matching engine publishers. They are not on the order path and hold no venue state. All an
arbiter does for a component pair is grant or refuse a lease when an instance asks, and promise its
vote to one instance at a time.

The name follows common usage. In MongoDB, for example, an arbiter is a member of a replica set
that votes in elections but holds no data and can never become primary, which is this role exactly.

### Two arbiters and a witness

The arbiters are themselves duplicated, and they decide which of them votes by the same lease rules,
with a third process, the witness, as their third voter:

- **Arbiter primary and arbiter secondary.** Each is a full arbiter. The one that holds a lease from
  the other or from the witness is *active* and votes for the components; the other is *passive*.
  The active arbiter tells the passive one the highest epoch it has granted in each component group,
  and the newest statement each group's leader has made about whether its follower may lead
  (`ArbiterStateRecord`), so a change of active arbiter forgets neither.
- **The witness.** A small process that keeps nothing. It answers the arbiters' lease requests, and
  never becomes active or passive itself.

An arbiter that becomes active grants no component lease for one lease period, because it cannot
know what the previously active arbiter had promised. During that wait, each component leader renews
its lease with its peer alone, so a change of active arbiter costs nothing while both instances of
every pair are running.

**How the components reach them.** Each component instance connects to both arbiters and sends every
lease request to both. The active arbiter answers; the passive one stays silent, because a refusal
from it would cancel the request the active arbiter is answering under the same id. Nothing connects
to the witness except the two arbiters.

**A leader's statement that its follower may not lead is held by both arbiters.** When the leading
sequencer trades without its follower, it says in its lease requests that its follower may not lead,
because the follower lacks commands the leader has acted on. That statement must survive a change of
active arbiter: if the arbiter holding it stopped, and the other became active without it, the other
could grant the lead to the follower that lacks those commands.

So each arbiter, active or passive, records the statement from the lease request itself, writes it to
disk, and then tells the leader that it holds it (`StatementHeld`). The leader acts on a command its
follower lacks only once one of these is true:

- its follower has received the statement and echoed it back;
- both arbiters have told the leader that they hold the statement;
- the active arbiter has told the leader that it holds the statement, and has heard nothing from the
  other arbiter for two lease periods, one renewal interval and one more lease period: ten seconds
  with the development environment's lease of three seconds and renewal interval of one second.

The third case exists so that the loss of the passive arbiter's machine does not stop trading. It is
safe because of what an arbiter does when it becomes active. The two arbiters send each other a
heartbeat every tick (`ArbiterHeartbeat`), and each heartbeat echoes the newest heartbeat received from
the other. An arbiter that becomes active looks at when it sent the heartbeat whose echo it last
received. If that was more than two lease periods and one renewal interval ago (seven seconds in the
development environment), the other arbiter may have confirmed a statement alone that this arbiter does
not hold, so it grants nothing until it hears from the other arbiter and receives its state. See
[A follower behind does not lead](a_follower_behind_does_not_lead.md).

### Three machines, and no more

Three votes need a majority of two, so any single machine can fail. Adding a second witness would
make four votes, needing three for a majority, and then losing any one machine would leave the
arbiters one failure from having no majority at all: more machines, less resilience. The way to
tolerate two failures would be five voters, which is the territory of a full consensus cluster.
Three is the chosen number.

**The witness must be independent of both arbiter machines**: on different power, a different network
switch, and ideally a different network segment. If it shared infrastructure with one arbiter, a
single failure could remove two of the three votes, and the arbiters could not choose an active one
at exactly the moment it was needed.

### Which programs share a machine {#ha_machine_layout}

| Machine | Programs |
|---|---|
| First | The primary sequencer, the primary matching engine and the primary arbiter |
| Second | The secondary sequencer, the secondary matching engine and the secondary arbiter |
| Third | The witness |

The order gateways and the other programs run on machines of their own, with the two instances of each on different machines.

**The layout is checked.** `deploy.py` refuses an environment that breaks one of these rules, naming the program, the machine and the rule, and
the tests check the environment files on every build (`scripts/environment_file.py`):

- The primary sequencer and the primary matching engine are on the same machine, and so are the secondary two.
- Every program is on exactly one machine.
- Where there is more than one machine, the two instances of a program are on different ones, and the witness shares a machine with neither
  arbiter.

**The sequencer and the matching engine share a machine because each order crosses between them twice**: the sequencer sends the
command to the engine, and the engine sends its report back. On one machine neither message crosses the network. Little safety is given
up. Trading needs both programs, so the loss of either one's machine means a change of leader whether they share it or not, and one
machine is less likely to fail than either of two. `ha_test.py` scenario 48 stops every program of one machine together.

**The leaders can still be on different machines.** The sequencers and the engines choose their leaders separately, so after one program
dies the leading sequencer can be on the first machine and the leading engine on the second. The venue is then correct but slower, and
the connection between them has to work across the network.

**The leading sequencer always waits for the network once for each record**, until the other sequencer confirms that it holds it. That is
what protects an order when a machine is lost.

In the development environment every program runs on one machine, so the loss of that machine is the loss of the venue. `prod.toml`,
`preprod.toml` and `test-1.toml` follow the layout.

### Why not a consensus library

Ready-made implementations of Raft and Paxos for C++, such as NuRaft and braft, were considered for
the arbiters and rejected:

- the state to agree on is tiny -- one record for each component group -- so a full consensus
  library would be far larger than the problem;
- C++ implementations of Raft are less widely used than those for Java or Go, and taking one on
  means inheriting subtle defects in code the project did not write;
- the lease rules used instead are small enough to be specified in TLA+ and model checked
  exhaustively, which was done ([Model checking](tla/findings.md)), so their correctness is shown
  rather than assumed.

[Arbiter](../venue/arbiter.md) and [Witness](../venue/witness.md) describe the two applications.

## Time

**Leases are timed on each machine's steady clock** (`std::chrono::steady_clock`), which never goes
backwards and is not changed when the wall clock is corrected. Each machine measures how long has
passed on its own clock, so a difference between two machines' clock readings does not matter. What
matters is a difference in the *rate* at which they run, and each lease is shortened by an allowance
for that ([Majority leases](majority_leases.md), section 9). On Linux the steady clock counts from
when the machine booted, and is the same for every process on the machine, which is what lets a
restarted process read back the expiry times of the promises it wrote to disk.

**Timestamps that cross machines** -- `TransactTime` on execution reports, and the time the
sequencer stamps on each record -- come from the wall clock. Auditors expect timestamps taken on
different machines to agree, so the wall clocks must be synchronised closely: in production, with
PTP, as [time_synchronisation.md](../operations/time_synchronisation.md) states.

---

## How long a failover takes

| What fails | What happens, and how long it takes |
|---|---|
| The leading sequencer | Its follower takes over once its promise and the arbiter's to the old leader have run out: about one lease period plus one renewal interval. `ha_test.py` scenario 1 measures about five and a half seconds, including the new leader's first orders. Orders sent in that time are sent again by their gateways and answered |
| The leading matching engine | Its follower takes over on the same timing, then catches up with the sequencer before it acts. Orders sent meanwhile are deferred, not lost, and answered once it has caught up |
| A leading process, restarted by its supervisor within the lease period | It keeps the lead, because its peer and the arbiter promised their votes to it. The interruption is the restart: about 0.6 seconds for a matching engine from dying to leading, most of it the engine's own start-up ([Process death](process_death.md)) |
| A gateway | The member reconnects to its other provisioned instance, typically within seconds; resting orders are kept for the comp id's grace period |
| An authentication service | None for a session already logged on; the next logon uses the other instance |
| The active arbiter | The other arbiter becomes active once the lease between them has run out, then waits one lease period before granting component leases. Component leaders renew with their peers meanwhile, so nothing changes for members |
| Every arbiter | Nothing, while both instances of each pair are running. If a leader then fails too, trading halts until an arbiter returns ([Majority leases](majority_leases.md), section 7) |

---

## What happens at each point of failure

| Situation | What happens |
|---|---|
| The leading sequencer dies before writing an order to its log | The gateway still holds the order, unanswered, and sends it again to the new leader, which sequences it; the member is answered |
| The leading sequencer dies after writing an order and replicating it | The follower holds it and takes over. It asks the matching engine for the highest order it has acted on and sends it any order its log holds above that; the member is answered ([commands_during_a_change_of_leader.md](commands_during_a_change_of_leader.md), section 3.5) |
| The leading sequencer dies after sending an order to the engine but before the report reached the member | The engine sends its report to both sequencers. The follower keeps every report, and on taking the lead forwards those its predecessor had not said it forwarded, marked as possible repeats ([change_of_sequencer_leader.md](change_of_sequencer_leader.md), section 4.4) |
| A matching engine restarts | It reads its open orders back from its region and catches up with the sequencer from the last position its book reflects |
| The log's last record is incomplete | It was never committed; replay stops before it |
| A record in the middle of the log is damaged | The sequencer stops, naming the file and the byte, rather than read past it |
| The disk holding the log is full | Writing a new segment fails and the writer raises an exception |
| Every arbiter and the witness are unreachable | Each leader renews with its peer; no leader can be replaced until an arbiter returns |

---

## Open design questions

| Question | Status |
|---|---|
| Disaster recovery to a second site | Not designed |
| Several instruments: one sequencer, or one per group of instruments | Not designed |

---

## See also

- [Majority leases](majority_leases.md) and [the model checking](tla/findings.md)
- [Write-Ahead Log](../durability/wal.md) and [replay](../durability/replay.md)
- [Architecture](../orientation/architecture.md)
- [Sequencer](../venue/sequencer_app.md), [Matching engine](../venue/matching_engine.md),
  [Arbiter](../venue/arbiter.md), [Witness](../venue/witness.md)
- [Secure comms](../operations/secure_comms.md), for the authentication service and TLS
