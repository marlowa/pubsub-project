# Deciding leadership by majority, with leases {#majority_leases}

This document describes how the venue decides which instance of a pair leads. It applies in two places:

- **A pair of component instances**: the two sequencers, the two matching engines, and the two matching engine publishers.
- **The two arbiters**, which decide between themselves which one is active.

The design has been specified in TLA+ and model checked, and [tla/findings.md](tla/findings.md) section 2 reports what
that checking found. Section 10 says where each part is implemented and what checks it.

---

## 1. The problem it solves

When a follower stops hearing from its leader, it cannot tell which of two things has happened:

- the leader has died, and someone must take over; or
- the follower has been cut off, and the leader is still running and trading.

From where the follower sits, the two look exactly the same. If it takes over in the first case, the venue keeps trading.
If it takes over in the second case, the venue has two leaders. Every design has to decide what to do given that the
follower cannot tell the difference.

An instance that promotes itself whenever it can reach no arbiter keeps the venue trading when the arbiters are down,
but when the real cause is a cut-off follower it produces two leaders. Model checking shows this happening (the
counterexample `lease-4-degraded-promotion` in section 2.4 of [tla/findings.md](tla/findings.md)), so no instance of this venue promotes itself.

The venue uses instead a rule taken from the standard literature on consensus: **an instance may lead only while a
majority of three voters agrees that it should, and each voter's agreement lasts for a fixed period and must be
renewed.** The agreement that lasts for a fixed period is called a lease.

## 2. The voters

Each decision has three voters. Two of them are the instances that may lead; the third never leads.

| Where the design is used | The two instances that may lead | The third voter |
|---|---|---|
| A component pair | The two instances of the component | The arbiter that is active at the time |
| The arbiters | The two arbiters | The witness |

A majority is any two of the three. An instance always votes for itself while it leads or asks to lead, so it needs the
vote of just one other voter: either its peer or the third voter.

## 3. The rules

1. **A voter grants a lease to at most one instance at a time.** When it grants one, it promises not to grant a lease
   to anyone else until the lease period has passed, counted from the moment it granted.

   This undertaking is what the rest of this document calls a **promise**. The word is the one used for the same idea
   in Paxos, the best known consensus algorithm. Granting a lease and making a promise are two sides of one act: the
   instance that receives the grant holds a lease, and the voter that gave it holds a promise. The lease tells the
   instance that it may lead until a certain time. The promise tells the voter that it must not let anyone else lead
   until that time. Two leaders could only exist if some voter broke a promise, so everything that makes the design
   safe comes down to voters keeping them. The hard case is a voter whose process restarts, because a promise held
   only in memory is lost with the process. Rule 6 says what each kind of voter does about that: an arbiter waits
   until any promise it might have made has run out, and a sequencer or matching engine instance writes each promise
   to disk before it grants, and reads it back when it restarts.
2. **An instance leads only while it holds an unexpired lease from its peer or from the third voter.** With its own
   vote, that is a majority. The instance counts each lease's period from the moment it *sent* its request, which is
   earlier than the moment the voter granted it. So the instance always believes its lease ends no later than the voter
   believes its promise ends. When its last lease runs out, the instance stops acting as leader: it sends nothing more
   on the order path until it holds a lease again.
3. **A leader keeps its lease by asking both other voters again, repeatedly.** It asks well within the lease period.
   Either voter granting is enough. These renewal requests also serve as the leader's heartbeats to its follower.
4. **An instance that is leading, or asking to lead, votes for itself**, so it grants nothing to its peer.
5. **An instance that has granted its peer a lease does not ask to lead until that lease has run out.** In practice
   this is the follower's heartbeat timeout: it is at least the lease period.
6. **A voter that restarts has forgotten what it promised, so it grants nothing for one lease period after it
   starts.** The same applies to an arbiter that becomes the active arbiter: it knows nothing of what the previously
   active arbiter promised, so it grants no component lease for one component lease period.

   A component instance does not forget, and so does not wait. It writes each promise to disk before it sends the
   grant, and while it leads it writes that it is leading. When its process restarts, it reads the record back and
   carries on from it: it votes at once, and if it was leading it asks to lead again at once, without the
   secondary's head start. This is what lets a supervisor restart a leading process without its peer taking over
   (section 5).

   The vote a leader gave itself is not carried across the restart. It was a vote for a process that has died, and
   the lease that process held died with it, so nothing can be acting on it. Keeping it would only make the restarted
   instance refuse a peer that took over while it was down; with the arbiters also down, that would leave the peer
   with only its own vote, and the group with no leader, for no reason.

   The record holds each promise's expiry as a time on the steady clock. On Linux that clock counts from when the
   machine booted and is the same for every process on it, so a time recorded by one process means the same moment to
   the next. After a reboot the time means nothing, so the record also holds the kernel's boot id
   (`/proc/sys/kernel/random/boot_id`), and a record from a different boot is ignored: the instance has then
   forgotten, and waits. A missing or damaged record is treated the same way. The expiry written is two seconds later
   than the true one, so that a follower granting a renewal every second rewrites the file about once a second rather
   than with every renewal. A later expiry only makes the restarted instance stricter, and that has a cost: an instance
   restarted before it has granted a renewal waits out the recorded expiry, the true promise plus the margin, before it
   may ask to lead. With a margin of ten seconds that wait was measured at 10.4 seconds, as long as the limit on
   automatic recovery ([BUG-0284](../bug_list.md#bug_0284)); with two it is at most about five, as long as an ordinary
   change of leader. If a promise cannot be written, it is not made: the instance
   refuses the request.

   The file is written and synced on a thread of its own (`BackgroundPromiseRecorder`), never on the thread that
   handles leases, which in the sequencer and the matching engine is the thread that handles orders. That thread
   starts a write, and learns at a later lease tick that it has finished, without a lock and without waiting. When
   fewer than one second remains between the promise's expiry and the record's, a fresh record is written in the
   background, so in normal operation it is on disk about a second before it is needed. When the record on disk does not
   cover a promise the instance is about to make -- when it first promises its vote to an instance, or when a write
   has not finished in that second -- it refuses the request with the reason `recording_promise` and starts
   the write that covers it. The candidate asks again at its next renewal interval, as it does after any refusal
   (rule 10), and is granted once the write has finished. A sync that takes seconds
   therefore never stops an instance answering lease requests ([BUG-0107](../bug_list.md#bug_0107)), and costs only
   the grants it delays. A write whose outcome takes half a second or more to arrive is logged with how long it took.

   The record that an instance leads, written when it starts leading, is written in the same way, and nothing waits
   for it: until it is on disk, a restart reads an older record and is stricter than it needs to be, never less
   strict.

   Each arbiter keeps such a record for its own lease, the one deciding which arbiter is active, so a supervised
   restart of the active arbiter does not make the other one active. An arbiter keeps no record of its votes for the
   components, so an arbiter that becomes active still waits before granting any component a lease. The witness and
   the matching engine publisher keep no record, and always wait.

   An instance resuming a lead it recorded may find its epoch refused as behind: an arbiter keeps no epoch on disk, so
   it first asks below the epoch it led in. It then asks again above that epoch at once, without the random wait of
   rule 10. That wait keeps two candidates from colliding, and there is no second candidate, because both other voters
   promised their votes to the instance resuming.
7. **Each voter remembers the highest epoch it has granted, and grants no lower one.** A new leader's epoch records
   which instance leads in it, as `pubsub_itc_fw/LeaderEpoch.hpp` already does, so no two instances ever lead at the same
   epoch. A voter that refuses a request says in its refusal what the highest epoch it has granted is.
8. **An instance that learns of an epoch higher than its own stops leading and asks again above it.** It can learn of
   one from a voter's refusal, or from a receiver on the order path that holds a higher epoch. Section 6 explains why
   this rule is needed.
9. **An instance asking to lead that receives its peer's request at a higher epoch gives up and grants it.** Without
   this, when both instances ask at the same moment and the third voter is down, each refuses the other, both give up,
   and the same thing can repeat for ever. Epochs record which instance leads in them, so the two requests never carry
   the same epoch, and exactly one instance gives way.
10. **An instance whose request to lead fails waits before asking again.** In the implementation this wait should vary
    from one attempt to the next, which is the usual way of making repeated collisions unlikely; rule 9 is what
    guarantees they end.

    A request fails when no voter has granted it a lease period after it was first sent. Until then the instance sends
    it again every renewal interval, at the same epoch. A voter that refused because its vote was promised to a leader
    that has since died grants as soon as that promise runs out, so the instance leads within a renewal interval of
    that moment instead of waiting out the rest of the lease period before asking again. With the primary matching
    engine leading first, the time orders are held when it dies and the secondary takes over is 2.4 seconds, where
    without the repeated request it is 4.8 ([voided_commands.md](voided_commands.md), section 8, step 3). Sending the
    request again is safe because it is the same request at the same epoch, and a voter applies the same rules to it as
    to the first copy: the TLA+ model's `ResendRequest` action, enabled by the constant `CandidateResends`, lets a
    candidate send it again at any time, and TLC finds no state with two leaders ([findings.md](tla/findings.md),
    section 2).

    An instance that, on one request, is refused by both other voters because each has promised its vote elsewhere
    -- its peer because it holds its own vote, and the third voter because it has promised it to the peer -- has
    learned that the peer leads. It stops asking for a lease period and the wait, and in that time grants the leader's
    next renewal and follows. Without this, an instance asking to lead refuses the leader's renewals while it asks,
    and with a wait of a quarter to three quarters of the renewal interval between requests (250 to 750 milliseconds
    against a renewal every 1,000) it can miss them for many seconds,
    never settling that it follows ([BUG-0195](../bug_list.md#bug_0195)). Both refusals are needed: a peer's refusal
    alone may come from a peer that is itself only asking, and a grant from the third voter may still be on its way.
11. **In the sequencer pair, a leader acts on a command its follower does not hold only once its follower, or both
    arbiters, or the active arbiter cut off from the other, have recorded that the follower may not lead.** The leader says on every lease request whether its peer may lead,
    as a numbered statement so that a late message cannot undo a newer one, and records it on its own disk first.
    Every leadership starts by saying the peer may not lead, and says it may only once the peer has acknowledged every
    record and the leader waits for its acknowledgements again. A voter that grants the request records the
    statement. The peer's grant echoes it; each of the two arbiters, active or passive, records it from the request,
    writes it to disk and confirms it with `StatementHeld`. The leader counts the statement as recorded once its peer
    has echoed it, or both arbiters have confirmed it, or the active arbiter has confirmed it alone. The active arbiter
    confirms alone only after it has heard nothing from the other arbiter for two lease periods, one renewal interval
    and one more lease period, which is ten seconds with the timings of section 9. The two arbiters send each other a
    heartbeat every tick (`ArbiterHeartbeat`), and each heartbeat echoes the newest one received from the other. An
    arbiter that becomes active looks at when it sent the heartbeat whose echo it last received. If that was more than
    two lease periods and one renewal interval ago, which is seven seconds, the other arbiter may have confirmed alone a
    statement this one does not hold, so it grants nothing until it hears from the other arbiter again and receives its
    state. A change of active arbiter therefore cannot lose a statement the leader relied on. A voter refuses
    a lease to an instance a statement it holds says may not lead,
    and an instance holding one about itself does not ask to lead. Any majority that could elect the follower then
    includes a voter that knows it lacks commands the matching engine acted on. The design, its decisions and its
    tests are in [a_follower_behind_does_not_lead.md](a_follower_behind_does_not_lead.md), and its model check in
    section 3 of [tla/findings.md](tla/findings.md).
12. **In the matching engine pair, the same statements say when the peer may not lead.** They are recorded, sent,
    echoed and refused on exactly as in rule 11, with one difference: every leadership starts by saying the peer may
    lead, because an engine that is behind catches up from the sequencer's WAL before it acts. A leading engine says
    its peer may not lead only for a reason it finds, which is that the two are configured to apply commands
    differently (section 5 of [deterministic_matching_engine.md](deterministic_matching_engine.md)), and says it may
    again once the peer is configured as it is. The model check of rule 11 covers the sequencer pair's starting
    statement; the engine pair's is not modelled. It is less restrictive, and nothing about orders depends on it: it
    only keeps an engine configured differently from leading.
13. **An instance writes the epoch it is about to ask to lead in to disk before it sends the request.** It waits for
    the write to reach the disk, and only then sends the request and notes the time it sent it. Its lease is counted
    from that time (rule 2), so however long the disk takes, none of it comes out of the lease. When the grant arrives
    the epoch is already on disk, and the instance acts on the lead at once. Writing it only once the grant had
    arrived would mean waiting for the disk while the lease runs, and on a busy disk the wait can be longer than the
    lease, so that the instance stops leading as it starts ([BUG-0228](../bug_list.md#bug_0228)).

    The epoch on disk is therefore the highest epoch the instance has granted, led in, or asked to lead in. An epoch
    asked for and never granted is spent, as one whose request was refused already is. After a restart the instance
    starts from the epoch on disk, so it may refuse its peer's request at an epoch below that one; the refusal names
    the higher epoch, and the peer asks again above it (rule 8). On a slow disk, the cost is that the request goes out
    later by the time the write takes. The model check is in section 2.9 of [tla/findings.md](tla/findings.md).

## 4. Why two instances never act as leader at the same moment

For both instances to act as leader at the same moment, each would need two of the three votes at that moment. There
are only three voters, so at least one voter would have to be giving its vote to both instances at once. Rule 1 forbids
that for a voter that remembers its promises. Rule 6 covers a voter that has forgotten them by restarting. Rules 4 and 5
cover the instances in their role as voters.

Rule 2 is what makes this hold even when messages are delayed and clocks are only approximately in step. The instance
holding a lease always thinks the lease ends no later than the voter thinks its promise ends. So by the time a voter
feels free to grant a lease to someone else, the instance that held its previous lease has already stopped relying on
it.

None of this depends on how long a message takes to arrive. A message that is delayed, or never arrives, can make the
venue slower to choose a leader. It cannot make two leaders act at once. The only timing assumption is that the clocks
on the machines run at nearly the same rate. The instance holding a lease shortens it by the largest difference in
rate allowed, so a small difference cannot break rule 2.

The epoch fencing that receivers already perform stays in place as a second defence. It no longer carries the whole
burden of keeping two leaders apart.

## 5. What happens in each failure

The table describes a component pair. The arbiters behave the same way, with the witness as their third voter.

| What fails | What happens |
|---|---|
| Nothing | The leader renews its lease with both its peer and the arbiter. |
| The arbiter pool, entirely | **Trading continues.** The leader renews its lease with its peer alone. |
| The follower | Trading continues. The leader renews its lease with the arbiter alone. |
| The leader's process, restarted by its supervisor within the lease period | The restarted leader reads its record, asks to lead again at once, and its peer and the arbiter grant it, because both promised their votes to it. It keeps the lead, and the follower does not take over (rule 6). |
| The leader, with the arbiters running | The follower's promise to the leader runs out, and so does the arbiter's. The follower asks to lead, the arbiter grants it, and the follower takes over. |
| The link between the two instances | The leader renews with the arbiter. The follower asks the arbiter to let it lead, and the arbiter refuses, because it has promised its vote to the leader. |
| The link between the leader and the arbiter | The leader renews with its peer. Nothing changes for members. |
| The leader is cut off from both its peer and the arbiter | The leader's leases run out and it stops acting. The follower takes over with the arbiter's vote. No moment exists at which both act. |
| **The arbiter pool and the leader, together** | **Trading halts** until an arbiter is back. See section 7. |
| The two instances are cut off from each other, and the arbiters are down | The leader's lease runs out, and it stops. Neither instance can gather a majority, so nobody leads until a link or an arbiter returns. |
| Both instances start, and the arbiters are down | One of them leads with the other's vote. No arbiter is needed to start. If both ask at the same moment, rule 9 decides between them. |

**Losing the arbiter pool alone never stops trading.** The purpose behind allowing promotion without an arbiter was
exactly this: the venue should not stop trading because of the failure of a component that holds no venue state and is
not on the order path. That purpose is kept. What is given up is the ability of a follower to take over when it can
reach nobody at all.

## 6. An epoch can go backwards, and how the venue recovers

Model checking found one way in which a new leader can begin at an epoch lower than one the other instance has led in.
It needs the third voter to forget the highest epoch it has granted, which happens when it restarts or when a different
arbiter becomes active:

1. Instance 2 is elected with the arbiter's vote at epoch 6, before instance 1 has heard anything from it. Instance 1
   still holds epoch 1 on disk.
2. The arbiter restarts, forgetting epoch 6, and waits out its lease period as rule 6 requires.
3. Instance 2's lease runs out and it stops acting.
4. Instance 1 asks to lead at epoch 5, the next epoch above its own in which it leads. The arbiter, which no longer knows
   of epoch 6, grants it.

This does not break the rule that two instances never act at once: instance 2 had already stopped. But receivers that
saw epoch 6 discard everything instance 1 sends at epoch 5. Rule 8 is the recovery: instance 1 learns of epoch 6 from
its peer's refusal to renew, or from a receiver, stops, and asks again at epoch 9. When its peer is running, instance 1
learns of epoch 6 at its first renewal. When its peer is down, only a receiver can tell it, which is why rule 8 names
receivers as well as voters.

Two things narrow this further. The active arbiter tells the passive one the highest epoch granted in each group, so a
change of active arbiter does not forget it; only both arbiters restarting does. Rule 8's recovery from a voter's refusal
is implemented. Its recovery from a receiver is not yet: receivers refuse the lower epoch but do not tell the leader, so
a leader regressed while its peer is down stays refused until the peer returns. The functional specification records
this as a gap under R-0064.

## 7. The one case in which trading halts

Trading halts when **the whole arbiter pool and the leader fail together**. The follower then hears from nobody. It
cannot tell whether:

- the leader has died along with the arbiters, in which case taking over would be safe; or
- the follower itself has been cut off from everything, and the leader is still running and trading, perhaps with
  the arbiters still running beside it.

If it took over in the second case, two instances would accept and match orders at the same time, and the venue's
record of what traded would split in two. So the follower waits. Trading resumes when any arbiter returns, or when the
follower can reach its peer again.

A note for members, in words that can be used as they stand:

> The venue runs every critical component as a pair, and a separate set of arbiter processes on other machines decides
> which member of each pair is in charge. If a component in charge fails, its partner takes over, which requires the
> arbiters' agreement. If the arbiters are also unavailable at that moment, the partner cannot tell whether the
> component it would replace has really stopped or has only become unreachable. Taking over in that situation could
> leave two components each believing it is in charge, each accepting and matching orders, with no way afterwards to
> say which trades are valid. The venue therefore stops trading until the arbiters are available again, rather than
> risk that.

This needs two failures at once: every arbiter machine, and the machine running the leading instance. The arbiter pool
is itself a majority of three machines (section 8), so losing it entirely already means losing two of those three.

## 8. The arbiters themselves

The arbiters use the same rules among themselves, with the witness as their third voter. An arbiter is active only while
it holds a lease from the other arbiter or from the witness. An active arbiter that can reach neither stops being active
when its lease runs out, and grants no component leases after that. So at most one arbiter is ever active, and that is
what allows a component pair to treat "the arbiter" as a single voter.

The component lease and the arbiter lease can have different periods. An arbiter that becomes active waits one component
lease period before granting any component lease (rule 6). During that wait, component leaders renew with their peers
alone, so a change of active arbiter costs nothing when every component pair has both instances running. An arbiter
that becomes active after losing touch with the other arbiter may also wait longer than that, until it has the other's
record of the leaders' statements, as rule 11 describes.

## 9. Timing

The lease timings are configuration, set once in each environment file's `[shared]` section so that every voter uses the
same values: `lease_period_milliseconds` (3000), `lease_drift_allowance_milliseconds` (250) and
`lease_renewal_interval_milliseconds` (1000). The configuration check refuses a drift allowance below two ticks of the
lease rules, which run every 100 milliseconds, and a renewal interval longer than half of the period less the allowance.

A follower takes over roughly one lease period plus one renewal interval after its leader dies: its own promise to the
old leader must run out, and so must the arbiter's. With these values, `ha_test.py` scenario 1 measures a sequencer
failover of about five and a half seconds, including the new leader's first orders.

The drift allowance covers clocks running at slightly different rates, which PTP keeps to microseconds in production
([time_synchronisation.md](../operations/time_synchronisation.md)), and the moment
between a leader checking its lease and what it then sends leaving the machine. Each machine measures elapsed time on its
own steady clock, so a difference between two clocks' readings does not matter; only a difference in their rates does.

A shorter lease period gives faster failover. The cost is that a leader stalled for longer than the lease period, by a
long garbage collection pause in a Java component or a machine under heavy load, loses its lease and stops even though
nothing has failed.

## 10. Where it is implemented, and what checks it

**Code.**

- The rules are in `libraries/pubsub_itc_fw/include/pubsub_itc_fw/`: `LeaseVoter.hpp` (rules 1, 6 and 7), `LeaseHolder.hpp` (rule 2),
  `LeaseParticipant.hpp` (rules 4, 5, 9 and 10), and `PairLeaseAgent.hpp`, which drives them for an instance: asking,
  renewing, asking again every renewal interval while a request is not granted, giving up a request no voter grants
  within a lease period, answering the peer, and reporting what changed. `LeaseTiming.hpp`
  reads and checks the timings.
- The sequencer, the matching engine, the matching engine publisher and the arbiter each own a `PairLeaseAgent`, and
  supply only the connections it sends on. An instance that stops leading stops acting at once.
- Rule 13: the sequencer and the matching engine give their agent an `EpochRecordedBeforeAsking`
  (`libraries/pubsub_itc_fw/include/pubsub_itc_fw/EpochRecording.hpp`), through
  `PairLeaseAgent::record_epoch_before_asking_through`. The agent calls it between choosing the epoch and sending the
  request, and notes the request as sent once the write has finished. `EpochRecording` does not write an epoch no
  higher than one it has already written, so nothing is written when the grant arrives. The arbiter and the matching
  engine publisher keep no epoch on disk and give the agent nothing.
- The arbiter votes for the components through `libraries/pubsub_itc_fw/include/pubsub_itc_fw/ComponentLeaseVoters.hpp`, which applies rule 6 to
  an arbiter that has just become active, and carries the highest epoch in each group across a change of active arbiter.
- Rule 11: the leader's agent makes the statement about its peer, records it in its promise record, and works out
  whether the statement has been echoed or confirmed (`PairLeaseAgent`). `PeerStatementsFlag` says, for each kind of
  pair, whether its leader makes statements at all, and if it does, whether each leadership starts by saying the peer
  may not lead, as the sequencers' does, or says so only for a reason it finds, as the matching engines' does. The
  matching engine publishers, and the two arbiters in deciding which of them is active, make none. Each arbiter keeps
  the newest statement from each pair's leader on disk in `ComponentStatementStore.hpp`, and decides from its contact
  with the other arbiter whether it may confirm a statement alone, and whether, on becoming active, it may lack one,
  in `VoterPeerContact.hpp`.
- The witness is a `LeaseVoter`.
- A component instance keeps its promises in `libraries/pubsub_itc_fw/include/pubsub_itc_fw/LeasePromiseStore.hpp`. The sequencer's file is
  `lease_promise.state` in its write-ahead log directory; the matching engine's is its epoch file's name with
  `.lease_promise` added; each arbiter's is `[lease] promise_file` in its configuration. The matching engine
  publisher keeps no record, so it waits after every restart.
- The messages are in `libraries/pubsub_itc_fw/include/pubsub_itc_fw/lease_messages.dsl`: `LeaseRequest`, `LeaseGrant`
  and `LeaseRefusal` between every instance and its voters; `StatementHeld`, from an arbiter to a leader, saying that
  the arbiter holds the leader's statement; and, between the two arbiters, `ArbiterStateRecord`, which carries the
  highest epoch granted and the newest statement in each group, and `ArbiterHeartbeat`.

**Tests.**

- `libraries/pubsub_itc_fw/tests/LeaseRulesTest.cpp`: one or more tests per rule.
- `libraries/pubsub_itc_fw/tests/LeaseSimulationTest.cpp`: a randomised simulation of a pair and its third voter, with
  messages delayed beyond a lease period or lost, links failing, and every party crashing and restarting, checking after
  every step that two instances never act as leader at once. A run in which the third voter's clock gains more than the
  drift allowance must find two leaders, which shows the check can fail.
- `libraries/pubsub_itc_fw/tests/PairLeaseAgentTest.cpp` and `libraries/pubsub_itc_fw/tests/ComponentLeaseVotersTest.cpp`.
  The agent tests restart a leader after its process has been down for 1.5 seconds, with and without its record, and
  show that it keeps the lead only with the record.
- `libraries/pubsub_itc_fw/tests/ComponentStatementStoreTest.cpp` and
  `libraries/pubsub_itc_fw/tests/VoterPeerContactTest.cpp`, for the arbiters' part in rule 11.
- `libraries/pubsub_itc_fw/tests/LeasePromiseStoreTest.cpp`: the record is read back during the same boot, and ignored
  when it comes from another boot, is missing, or is damaged.
- `scripts/ha_test.py`, which runs the whole venue. Scenario 8 checks that an arbiter left with only its own vote does
  not become active, scenario 9 the halt of section 7, and scenario 15 each step of a follower being granted the lead.

**Requirements.** R-0146 states the majority rule, R-0147 the halt in section 7, and R-0059 the wait of an arbiter that
does not know what was promised. R-0093 is qualified: when the surviving instance is the follower, it needs an arbiter to
take over.

**How it was checked before it was built.** [tla/findings.md](tla/findings.md) section 2 gives the results. In summary:
two instances acting as leader at once was not found in any of seven exhaustive runs covering crashes, restarts of the
third voter and link failures, with between 4 and 85 million states each. Removing any one of rules 2, 5 and 6, or adding
promotion without a majority, produces two leaders acting at once within a few steps. With the third voter down for good,
the two instances always elect a leader between themselves, and they fail to without rule 9 or without the peer's vote.
The install step reruns those counterexamples with the TLC model checker
(`scripts/tla_trace_pages.py`, the `tla_trace_pages` target), and fails if any of them no longer
breaks the property it is listed against; without Java or `tla2tools.jar` the step is skipped with a
message.
