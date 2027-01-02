# Pacing the matching engine's reports {#pacing_the_engines_reports}

**Status: built (BUG-0234 closed 9 November 2026; BUG-0255, section 7, closed 18 November 2026).** Sections 1 to 6
are the design for [BUG-0234](../bug_list.md#bug_0234), and section 6 records the three decisions it needed, each agreed
with Andrew on 9 November 2026. Section 7 is the design for [BUG-0255](../bug_list.md#bug_0255), agreed with Andrew on 18
November 2026, with pieces of 2,000 orders.

## 1. The problem

A matching engine sends an execution report to the sequencers for every command it applies, on its
connections for reports. The framework limits how much may wait to be written on one connection:
65,536 sends, `ReactorConfiguration::connection_waiting_sends_maximum`. A connection that reaches the
limit is taken to belong to a peer that has stopped reading, so the framework closes it and connects
again two seconds later.

In normal running that limit is never approached, because the engine applies commands only as fast as
the sequencer sends them, and the sequencer reads the reports as fast as it sends the commands. A
catch-up is different. The sequencer's reading thread sends the engine every command it lacks as fast
as the connection takes them, and the engine applies them far faster than one command at a time from
members. In the check that runs an engine on a copy of scenario 80's WAL, an engine applied 200,000
orders in 0.44 seconds, the queue on its connection for reports reached 65,536 sends, and the framework
closed the connection. The engine carried on sending on the closed connection, and the reactor dropped
each of those reports. 112,629 of the 200,000 reports never reached the WAL, and nothing said which.

## 2. What already exists

Each of the three pieces this design needs is already in the framework and already in use.

- **`ApplicationThread::pause_reading` and `resume_reading`.** These stop the reactor reading from a
  connection, and start it again. While reading is paused, the kernel's receive buffer fills and TCP
  stops the peer sending, so nothing is lost or refused. The sequencer uses them in `OrderRelease`, and
  the matching engine uses them to hold a sequencer's connection in a test setting.
- **`ApplicationThread::request_writable_notification`.** This asks for one call of
  `on_connection_writable` when the connection has nothing waiting to be written: no send part-written
  and nothing in its queue of waiting sends. So the call means that every report sent so far has been
  handed to the kernel. The gateways use it to send their unanswered commands again 256 at a time
  (`PacedResend`).
- **The sequencer's reading thread already sends at the pace the connection takes.** It sends 256
  records, asks to be told when the connection can take more, and sends the next 256 only then
  (`WalReadingThread`). So if the engine stops reading its connection from the sequencer, the
  reading thread stops sending without anything more being built on the sequencer's side.

## 3. The design

### 3.1 The rule

The engine counts the reports it has sent on its connection for reports to the leading sequencer and
not yet seen written, and the bytes they take. When there are 4,096 reports, or 16 MB of them, whichever comes first, the engine:

1. pauses reading on its connections from the sequencers, on which commands arrive;
2. asks to be notified when the connection for reports has nothing waiting to be written.

When the notification arrives, every report sent has been handed to the kernel. The engine sets both
counts to zero and resumes reading. So the queue of waiting sends on the connection for reports never
holds much more than 4,096 reports, against a limit of 65,536, and the catch-up runs at the speed the
sequencer reads the reports.

### 3.2 How the wait reaches the sequencer

While reading is paused, commands the sequencer sends stay in the engine's kernel receive buffer.
When that buffer is full, TCP stops the sequencer's reading thread sending, and its next request to
be told the connection can take more is not answered until the engine reads again. Nothing is
queued in the engine's own memory, and nothing new is built in the sequencer.

**Commands already read when the pause takes effect.** A pause is a request to the reactor, and the
reactor may already have read some commands into the engine's queue by the time it acts on it. The
framework's own description of `pause_reading` warns of this. There can be up to 1,024 of them (section
3.4). The engine holds them, in the order they arrived, and applies them once the leading sequencer has
read the reports waiting, before it reads any more. Applying them at once would be safe if each caused one
report, but each may be a cancel of a hundred or more of a session's orders
([cancel_on_disconnect_where_the_orders_are.md](cancel_on_disconnect_where_the_orders_are.md), section 3.3):
an engine catching up over 200 such commands of 500 orders each, without holding them, had 85,944 reports
waiting on a connection that allows 16,384, and the framework closed it (30 December 2026). `CancelInPieces`
holds them, as it does while a cancel is unfinished (section 7.2).

### 3.3 When it applies

The rule applies at all times, not only during a catch-up. In normal running the count never reaches
4,096, because the engine's output follows the rate at which members send orders, so the rule never
pauses anything and costs one counter on each report sent. Applying it at all times means there is one
rule, and it also covers any other burst of reports, not only the ones a catch-up causes. This is
decision 2.

### 3.4 Which connection for reports is paced

The engine sends every report to both sequencers: the leading sequencer forwards it to the member and
the other keeps it in case it takes the lead. The design paces on the connection to the leading
sequencer only, so that a slow follower sequencer cannot slow the venue. That follows principle V11:
a loss of resilience is not a loss of service. The cost is that the follower's connection can still
fill and be closed during a long catch-up, and the follower sequencer then lacks some of the reports
it keeps for a change of leader. Section 4 makes that visible. This is decision 1.

**How the engine knows which connection goes to the leading sequencer.** The order connections the
sequencers open to the engine say nothing about which sequencer opened them, so each sequencer announces
its role and epoch with `RoleAnnouncement` on the engine's connection for reports to it: when the
connection is established, and again on every change of role. The engine paces on the connection whose
sequencer says it leads, under the higher epoch if both say so (agreed with Andrew, 9 November 2026).

**What made the pause too late, and the change that fixes it.** Measured on 9 November 2026, the pause
took effect only after tens of thousands of commands already in the engine's queue had been applied:
up to 34,121 reports were outstanding. The reactor reads a connection carrying messages into the
thread's queue without limit. The framework therefore limits the messages from one connection waiting
in a thread's queue ([bounding_messages_waiting.md](../framework/bounding_messages_waiting.md)), and the
engine limits its order connections from the sequencers to 1,024.

### 3.5 The limit

4,096 reports, a constant beside the code that uses it. It must stay well below
`connection_waiting_sends_maximum`. The engine checks this when it reads its configuration and refuses
to start if the waiting-sends limit is less than four times the pacing limit, as the gateways already
do for their paced resend.

**The limit in bytes is a required setting**, `[order_book] reports_waiting_bytes_maximum`, 16 MB. It is for large
reports. An order may be up to 32 KiB, and the report of a new order repeats its underlyings and parties, so 4,096 reports
could take 128 MB. At 1,000 bytes a report, 4,096 of them take 4 MB and the limit of 4,096 is reached first. The limit in
bytes is reached first when they average more than about 4,000 bytes.

**More can be sent after either limit is reached.** Up to 1,024 commands are already in the engine's queue, and a cancel of
many orders may be part of the way through a piece. `EngineReportPacing::most_bytes_on_their_way` adds the largest reports all
of those could produce: about 63 MB when the limit is 16 MB. The engine refuses to start if either of these is smaller than that:

- **`[reactor] connection_waiting_bytes_maximum`**, 96 MB, at which the framework closes the connection.
- **`[order_book] reports_kept_bytes`**, 160 MB, or a report could be needed again after the engine had overwritten it.

**When a connection is made again**, the reports the sequencer lacks are sent up to the same two limits at a time, and the rest
as the connection writes them.

## 4. A connection for reports lost while reports are still to be written

Separate from pacing, and agreed as decision 3. When a connection for reports is lost, the engine stops sending on it, and logs one line at Warning naming the sequencer and
the range of commands whose reports were sent on it and may not have been written.

Those reports are not lost. The engine keeps its most recent numbered reports, asks the sequencer which one arrived last when the connection is made again, and sends the later ones
([matching_engine.md](../venue/matching_engine.md), BUG-0412). Only when one of them can no longer be sent is an Error logged, with the numbers of those missing.

## 5. Steps, and how each is known to be right

1. **A class that keeps the count and decides when to pause and resume**, with no connections of its
   own, so that it can be unit-tested with a fake. The tests cover: no pause below the limit; a pause
   at the limit; a resume on the notification; reports sent while paused counted; and a connection
   lost while paused, which must resume reading and not wait for a notification that will never come.
   Each test is made to fail on purpose first.
2. **The engine uses it**, pausing its order connections from the sequencers and asking for the
   notification on the connection to the leading sequencer.
3. **The failure reproduced on demand, before the fix is trusted.** Scenario 80's check passes or fails
   depending on the relative speed of the two processes. A test setting that turns pacing off, used with
   a smaller waiting-sends limit, makes the loss happen every time. With pacing off, the copy of the WAL
   must be short of reports; with pacing on, it must hold all 600,000 records. The check is run several
   times each way.
4. **The time a catch-up takes**, measured with pacing on and off, so that the cost is known. It should
   be close to the time the sequencer takes to read the reports, since that was always the real limit.
5. **Section 4**, with a unit test of the Error and a run in which the connection for reports
   is closed during a catch-up on purpose.

## 6. Decisions

### Decision 1. Is pacing on the leading sequencer's connection only? (Yes or no.)

**Decided: yes.** Pacing on both connections would let a slow follower sequencer slow the venue, against
principle V11. The cost is that the follower can still lose reports it keeps for a change of leader
during a long catch-up, and section 4 says so when it happens.

### Decision 2. Does the rule apply at all times, not only during a catch-up? (Yes or no.)

**Decided: yes.** In normal running it never pauses anything, it costs one counter for each report, and
one rule is simpler than a rule that switches on and off. It also covers bursts that have nothing to do
with a catch-up.

### Decision 3. When a connection for reports is lost, does the engine stop sending on it and log one Error naming the commands whose reports may be lost? (Yes or no.)

**Decided: yes.** Today the loss is silent apart from one line per dropped report, and none of those
lines says which member's report it was.

## 7. A command that cancels many orders {#cancelling_many_orders}

### 7.1 The problem

The rule in section 3 pauses the commands arriving, so it can act only between two commands. Three commands cancel
many orders at once, each carried out today in a single call:

- `CancelSessionOrders`, written when a member's grace period after its connection ended runs out, cancels
  resting orders of that session, at most the number the command states. The sequencer writes several for a session with
  many orders, each for 100, so in normal running none is large enough to need the pieces below;
- `CancelBook` cancels every order on the book placed at or before a given command;
- the close (a `TechnicalEvent` entering the phase `Closed`) cancels every order still open.

Each sends a report for every order it cancels. A member that kept 450,000 orders resting had them cancelled in one
call that took between 0.9 and 2.3 seconds on the development machine, and the call sent 450,000 reports at once.
Two harms follow.

- **Nothing paces those reports.** They are far more than the 65,536 sends a connection may have waiting. When the
  sequencer reads them more slowly than the engine sends them, the framework closes the connection, and the reports
  on it are lost. In the check that replays the WAL into a fresh engine after scenario 115 of `ha_test.py`, which
  reads reports slowly on purpose, 1,797,760 reports were lost this way.
- **Nothing else runs on the engine's thread during the call.** The engine's lease is renewed by a timer that runs
  between messages, and by grants that arrive as messages. Two such cancels one after the other kept both from running
  for longer than the lease of 3 seconds, and the leading engine stopped leading although nothing had failed.

The time grows with the number of orders. Neither a longer lease nor a higher limit on waiting sends removes the
problem: a member with two million resting orders would pass either.

### 7.2 The design

**A cancel of many orders is carried out in pieces of 2,000 orders.** The engine cancels up to 2,000 orders, sends
their reports, and returns to its thread's run loop. It sends itself a message that continues the cancel, so the run
loop handles what is already waiting before the next piece: lease ticks, lease grants, the notice that a connection
for reports has nothing waiting, queries, and role announcements. 2,000 orders take a few milliseconds on the
development machine, short against the lease tick of 100 milliseconds and the lease of 3 seconds.

**Why 2,000.** Each cancelled order causes up to two messages on a connection for reports: its execution report and,
for a cancel of a session's orders, its outcome. A piece of 2,000 orders sends at most 4,000, no more than the 4,096
reports at which pacing pauses. A piece is carried out only while fewer than 4,096 wait, so fewer than about 8,100 ever
wait, below the lowest limit on waiting sends the engine accepts, 16,384, four times the pacing threshold (section 3.5).
The code checks the relation when it is compiled. A piece of 10,000 orders, 20,000 sends, is too many: measured on 18
November 2026 in the check that runs an engine on a copy of the WAL, which allows 16,384 waiting sends, one such piece
filled the connection, the framework closed it, and the reports on it were lost.

**Between pieces, the rule of section 3 applies as it does between commands.** When 4,096 reports are waiting
unwritten on the connection to the leading sequencer, the next piece waits until that connection says it has nothing
waiting. So a cancel of any size runs at the speed the sequencer reads its reports, and no connection reaches the
limit of 65,536 waiting sends because of it.

**No other command is applied while a cancel is unfinished.** When a cancel starts, the engine pauses reading its
connections from the sequencers, as it does when pacing. Commands already in its queue are held, in the order they
arrived, and applied once the cancel is finished. The reactor stops reading a connection from a sequencer when 1,024
of its messages are waiting in the engine's queue (section 3.4), so at most that many are held. Anything that would
change the book or the highest command acted on waits in the same way: a catch-up asked for or resent, and the
consequences of a change of role.

**The result is the same as one call's.** The orders are cancelled in the order one call cancels them, and each
report's ExecID is made, as now, from the command's sequence number and the report's place among its reports, counted
across the pieces. The book is published to the command's sequence number only once the last piece is done. The
highest command acted on moves to it when the command starts, as for any command, so a command resent while the cancel
was under way, including the cancel itself, is held and then passed over as one at or below the highest acted on. So
both engines, and an engine catching up on the WAL, cancel the same orders with the same reports, whatever ran between
the pieces.

**A restart during a cancel.** Recovering the book from the open-order region ignores every change above the published
position, so an engine restarted part way through a cancel finds the book as it was before the cancel, and applies the
whole command again with the same reports. The engine records the command it is applying in the region
(`OrderBook::set_applying`) for the whole of the cancel, so a process that dies during it is taken, on restart, to have
died applying that command (docs/availability/voided_commands.md, section 4), as it is today during the one call; the
pieces make that time longer, not different.

### 7.3 Steps, and how each is known to be right

1. **The pieces in the state machine**, with unit tests: a cancel of more than a piece's orders is carried out in pieces
   and gives the same reports, with the same ExecIDs and in the same order, as one call; the book is published only
   after the last piece; no other command may be applied before it; a cancel of fewer orders than a piece is finished
   in one. Each test is made to fail on purpose first.
2. **The engine runs them**, holding commands while a cancel is unfinished, and pacing between pieces, through
   `CancelInPieces`. Unit tests: what arrives during a cancel is acted on after it, in order; a held command that starts
   another cancel waits for it; no piece is carried out while pacing holds the commands, and the next is asked for when
   pacing lets them go.
3. **Scenario 115 of `ha_test.py`** checks that no matching engine loses its lease, and the check that runs engines on
   a copy of the WAL is run after it, and must receive every report. Both must fail without the change. The scenario
   decides from test events, as every high availability test does ([test_events.md](test_events.md)): the matching
   engine's `SessionOrdersCancelled` says it has finished a session's cancel and how many orders it cancelled, the
   sequencer's `SessionCancelWritten` says the cancel was written, and `LeaseChanged` and `RoleChanged` say whether a
   lease ran out or a leader stopped leading.

