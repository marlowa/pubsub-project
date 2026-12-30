# Cancel on disconnect, carried out where the orders are {#cancel_on_disconnect_where_the_orders_are}

**Status: built.** This is the design for [BUG-0090](../bug_list.md#bug_0090) and
[BUG-0091](../bug_list.md#bug_0091). All three decisions in section 7 were agreed with Andrew on 9 November 2026, and the
design is built as described here; section 8 says where.

## 1. The problem

A member can ask, at logon, for its resting orders to be cancelled if its connection ends, and how long the venue should
wait first (the grace period). Today the gateway carries this out from its own view of the session's open orders,
`FixSession::open_orders`, which it builds only from the execution reports that pass through it:

- **a restarted gateway** holds an empty view for every order placed before the restart, so when the member later
  disconnects it cancels nothing, and logs nothing ([BUG-0090](../bug_list.md#bug_0090));
- **a gateway that dies** carries out nothing at all for the sessions it held, which is R-0113's case;
- **a member that reconnects within its grace period** keeps its orders, but the gateway releases its record of them
  rather than attaching them to the new session, so when that session drops it cancels none of them;
- **the instructions themselves** are held only by the gateway that received them, so a restarted gateway applies the
  venue's default instead of what the member asked for ([BUG-0091](../bug_list.md#bug_0091), R-0103).

What the gateway does now, and which any design must keep: after an unexpected drop it waits the grace period, so that
a member that comes back in time keeps its orders; after a clean Logout, or with a grace period of zero, it cancels at
once; and it never cancels a GoodTillCancel or GoodTillDate order, which the member placed to outlive the session.

## 2. What is already decided

- **Where the instructions are kept** ([session_binding.md](session_binding.md)): they travel with the session's sequence
  numbers. `SessionBound` carries them to the sequencer, and `SessionBoundAck` returns them to a gateway taking the session
  on. "The member said nothing" and "the member said no" must stay different states in both messages.
- **Who carries out the cancel** (the BUG-0090 entry and `docs/book`): the component that owns the orders, the matching
  engine, which keys its book on the session, so what a session has resting is known there and survives a restart in its
  region. The gateway reports the disconnection and the terms; it does not walk a view of its own.

## 3. The design

### 3.1 The sequencer is told, or notices, that a session ended

- **A gateway that is running** tells the sequencer the session has ended with the `SessionUnbound` it already sends,
  which now says whether the member logged out cleanly (`logged_out`). It no longer cancels anything itself.
- **A gateway that dies** sends nothing, but the leading sequencer sees its connection lost, and treats every session bound
  through that gateway as ended without a clean Logout. That is R-0113's case, and it is the reason the sequencer, not the
  gateway, has to do this.

### 3.2 The sequencer waits the grace period, durably

The sequencer holds each session's instructions (3.4). When a session ends, it writes a record into the WAL saying so,
`SessionEnded`, with the time and the grace period that applies: none after a clean Logout or with a grace period of zero, otherwise the
member's or the venue's. Written into the WAL, the pending cancel survives a change of leader: a sequencer that takes
the lead finds it in its own WAL and keeps waiting from the time recorded.

If the member binds again before the grace period runs out, through any gateway, the pending cancel is withdrawn, and
that is recorded too (`SessionEndWithdrawn`). Otherwise, when it runs out, the leader writes a command, `CancelSessionOrders`, naming the session.

### 3.3 The matching engine cancels the session's orders

`CancelSessionOrders` is sequenced like any other command. The engine applying it cancels the session's resting orders
except GoodTillCancel and GoodTillDate orders, oldest first, and sends an execution report for each, which reaches the member
when it next connects, as reports do now. Because it is a command in the WAL, both engines apply it the same way, a
catch-up replays it, and nothing depends on a timer in the engine.

**A session with many orders is cancelled by several commands.** Commands are applied one after another, so a single
command that cancelled 100,000 orders would keep every other member waiting until it was done and its 100,000 reports had
passed through the sequencers. One command therefore cancels at most `[cancel_on_disconnect] orders_per_command` orders,
and the sequencer writes another when the session may have more. Commands from other members that arrive meanwhile are
numbered between two of them, and are applied between them.

**How the sequencer knows that another command is needed.** It does not know how many orders a session has. The WAL tells
it: every execution report in it names the command that produced it. Once the WAL holds as many reports of a session's
latest `CancelSessionOrders` as that command could cancel orders, the session may have more, and the leading sequencer
writes the next command. If a report of any later command arrives first, the command cancelled fewer than it could, and
the cancel is finished. When the session had an exact multiple of the number, one more command is written and finds nothing
to cancel. Waiting for the reports also keeps the commands from running ahead of what the sequencers can take in.

**Which orders are cancelled.** The first command carries its own sequence number as `orders_placed_through`, and every
later one carries the same number. An order the member places after the first command, having logged on again while the
cancel goes on, is never cancelled by it. The orders it had before are all cancelled, although it has come back: its grace
period had run out. Until its turn comes, one of those orders can still trade, or be cancelled by the member itself, and the
commands pass over it then.

**A change of leader part of the way through.** Every sequencer counts the reports as it writes or receives them, so one that
takes the lead, or starts and reads its WAL, knows whether another command is due, and writes it. An engine finds the
session's orders by walking its whole book once, for the first command, and keeps what is left in memory. An engine that
did not apply the first command walks its book when it meets a later one, and finds the same orders in the same order,
because an order placed by then can only have left the book.

**How many orders a command cancels.** 100. Measured on the development machine on 30 December 2026, a member with 100,000
open orders logging out while another trades at 2,000 orders a second (scenario 191), one run of each row that does not say otherwise:

| Orders for each command | The whole cancel takes | The other member's 99th percentile wait |
|---|---|---|
| all, one command | 0.32 s | 386 ms |
| 500 | 0.42 s | 2.8 to 2.9 ms (two runs) |
| 250 | 0.45 s | 1.8 ms |
| 100 | 0.43 to 0.52 s | 0.8 to 1.0 ms (three runs) |

The longest single wait, 20 to 25 milliseconds in every row but the first, belongs to the load client's first orders, sent
as it starts and before the cancel.

### 3.4 Where the instructions come from

As decided: the authentication service gives them to the gateway at logon, the gateway sends them on `SessionBound`, the
sequencer keeps them with the session, and `SessionBoundAck` returns them to a gateway taking the session on. Every
sequencer, leading or not, is sent every `SessionBound`, so a new leader has them without a record in the WAL, as it has
where each session is bound. A binding that states nothing leaves what an earlier binding stated, and a logon that
restarts the session's numbering does not discard them.

**The venue's default** is configured for each gateway instance, in its `[cancel_on_disconnect]` section, not once for the
venue. So the gateway binding a session states its own settings on `SessionBound` too, and the sequencer applies, for each
part the member has not stated, the default of the gateway that last bound the session.

### 3.5 What the gateway keeps

The gateway sends no cancels, and keeps no list of a session's orders ([gateway_refusals.md](../venue/gateway_refusals.md)).
It says, at Info and as a test event, what the venue will do with a session's orders when the session ends. It keeps a
session that ended for its grace period, so that it can say whether the member came back in time, and stop keeping the
session's unanswered commands once it has not.

## 4. What this costs

Two small records in the WAL for each session that ends with orders resting, and a third if the member comes back in
time; one command for each 100 orders cancelled, instead of one cancel for each order. A timer in the leading sequencer for
each pending cancel, checked on its housekeeping tick.

## 5. What it does not change

The grace period's meaning, the exclusion of GoodTillCancel and GoodTillDate orders, what a member is sent, and the
binary gateway's and the FIX gateway's behaviour from the member's side, apart from now being carried out after a
gateway restart or death.

## 6. Steps, and how each is known to be right

1. Scenarios first, each failing against the code as it is: a member with cancel on disconnect places orders, the
   gateway is restarted, the member disconnects, and its orders must be cancelled after the grace period (BUG-0090); and
   the same with the gateway killed instead (R-0113); and a member that asked to keep its orders, with the gateway
   restarted, must keep them (BUG-0091).
2. The instructions on `SessionBound` and `SessionBoundAck`, with "said nothing" and "said no" kept apart.
3. `SessionEnded`, the gateway-death case, the records in the WAL and the grace timer in the sequencer, with unit tests
   of the timing: cancelled at once after a clean Logout; after the grace period after a drop; not at all if the member
   binds again in time; and kept across a change of leader.
4. `CancelSessionOrders` in the engine, with unit tests that it leaves GoodTillCancel and GoodTillDate orders and cancels
   the rest, and the replay check.
5. The scenarios in step 1 pass, and the full high-availability suite.

## 7. Decisions

### Decision 1. Does the leading sequencer hold the grace period and write the cancel as a command? (Yes or no.)

Agreed: **yes**. Only the sequencer is running in every case that matters, it already learns of every session from
`SessionBound`, and writing both the pending cancel and the cancel itself into the WAL keeps them through a change of
leader and makes the engine's action deterministic. The alternative, a timer in the engine, would have to be reproduced on
replay, which the engine's design does not allow for timers of its own.

### Decision 2. Is a gateway's death treated as every session it held ending without a clean Logout? (Yes or no.)

Agreed: **yes**. It is what R-0113 asks for, and the grace period still protects a member whose gateway died: it
reconnects through the other gateway within the grace period and keeps its orders.

### Decision 3. One `CancelSessionOrders` command for each session, rather than one cancel for each order? (Yes or no.)

Agreed: **yes**. The engine knows the session's orders; the gateway, after a restart or death, does not. One command
also replaces the burst of per-order cancels a large session produces today. Decision 4 divides the command when the session
has many orders.

### Decision 4. Is the cancel of a session with many orders written as several smaller commands? (Yes or no.)

Agreed: **yes** (Andrew, 30 December 2026). Other members' orders are then applied between them instead of waiting for the
whole cancel. The member's orders are cancelled over a slightly longer time, and one can trade in between. The alternative
was a limit on how many orders one member may have open.

## 8. Where it is built

- **Messages** (`venue_messages.dsl`): the instruction on `SessionBound` and `SessionBoundAck`, and the binding gateway's
  defaults on `SessionBound`; `logged_out` on `SessionUnbound`; the records `SessionEnded` and `SessionEndWithdrawn`; the
  command `CancelSessionOrders`.
- **Sequencer**: `MemberSessions` keeps each session's instruction and the binding gateway's default
  (`applied_instruction`); `SessionCancelsPending`, kept from the WAL by `VenueStateFromTheWal`, holds the cancels waiting;
  `SequencerThread::session_ended`, `session_bound_again` and `carry_out_due_session_cancels`, the last checked once a second,
  write the records and the first command while leading. `write_next_session_cancels`, called for each report from the
  matching engine and once a second, writes the commands that follow it. A catch-up sends an engine the command, as it sends every command
  (`EngineRecordFromWal`), and not the two records.
- **Matching engine**: `OrderBook::choose_session_orders` and `MatchingEngineStateMachine::apply_cancel_session_orders`;
  `wal_replay_check` applies the command as the engine does.
- **Tests**: unit tests in `MemberSessionsTest`, `SessionCancelsPendingTest`, `VenueStateFromTheWalTest` and
  `MatchingEngineStateMachineTest`; scenarios 106 (gateway restarted), 107 (gateway killed), 108 (a member that asked to
  keep its orders) and 109 (a member that drops for good), with scenario 19 for the grace period and scenario 50 for the
  orders after an engine restart, and scenario 191 for a member with 100,000 orders cancelled while another trades.
