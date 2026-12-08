# FIX sequence numbers, gaps and gap fill

A primer, written for someone who knows the venue but not the FIX session layer, followed by
what this venue actually does and where it departs from the specification.

Everything below is FIXT.1.1, which is the session layer this venue uses. Check the version
before trusting anything else you read about FIX sequence handling.

---

## Which specification this is, and why so much material misleads

Up to FIX 4.4 there was one specification covering both layers: how a session is established
and kept in step, and what an order looks like. From FIX 5.0 the two were split. The session
layer became a separate specification called **FIXT**, versioned independently, so that the
business messages could evolve without disturbing the machinery underneath.

This venue uses **`BeginString=FIXT.1.1`** with **`DefaultApplVerID=FIX.5.0SP2`**, which is why
there are two data dictionaries in `libraries/fix_codec/data_dictionary/` rather than one:

- `FIXT11.xml` — the session layer. Logon, Logout, Heartbeat, TestRequest, **ResendRequest**,
  **SequenceReset**. Everything in this document.
- `FIX50SP2.xml` — the application layer. NewOrderSingle, ExecutionReport, OrderCancelRequest.

Most tutorials and blog posts describe FIX 4.2 or 4.4. The session mechanics are largely the
same but differ in detail, so material written for those versions can be wrong here without
looking wrong. FIXT.1.1 governs.

---

## The one idea underneath all of it

**Every message a side sends carries a sequence number, `MsgSeqNum` (tag 34), starting at 1 and
incrementing by exactly one, and the receiver checks it.**

Two counters per side, and they are independent. The venue numbers what it sends; the member
numbers what it sends. Neither renumbers on reconnect: the series belongs to the *session*, not
to the TCP connection, and can run across many connections over a day.

That is the whole mechanism. FIX is carried over TCP, which already guarantees that bytes
arrive in order and unduplicated *within one connection*. What TCP cannot tell you is whether
anything was lost when a connection died, or whether the process at the far end lost messages
it had accepted but not yet acted on. Sequence numbers survive the connection and answer both.

A receiver comparing a message's number against what it expected has exactly three cases:

| observed | means | response |
|---|---|---|
| equal to expected | normal | process it, increment expected |
| **higher** than expected | messages are missing | a **gap** — ask for them |
| **lower** than expected | already seen it | serious error unless flagged as a duplicate |

The third case means the far side has gone backwards, which should not happen. The
specification calls it a serious error and the usual response is to log out rather than guess.
The exception is a message marked as a possible duplicate, which is what a resend looks like;
see below.

---

## What a gap is

A gap is the second case: a message arrives with a higher number than expected.

Suppose the venue has sent messages 1 to 100 and the member has processed all of them, so it
expects 101 next. The connection drops. While it is down the venue sends 101 through 150 into a
socket that no longer works. The member reconnects, and the next thing it receives is numbered
151.

The member expected 101 and got 151. It does not know what was in 101 through 150 — it may not
even know that they exist — but it knows something is missing, because the numbering says so. It
must not simply carry on: 101 through 150 might be execution reports saying its orders filled.

Note what the member does **not** do: it does not discard 151. It holds it, asks for the gap to
be filled, and processes everything in order once it arrives.

---

## Asking for the missing messages: ResendRequest (35=2)

The member sends a `ResendRequest` with two fields:

- **`BeginSeqNo` (tag 7)** — the first message it wants.
- **`EndSeqNo` (tag 16)** — the last message it wants.

Three forms are permitted:

| what is wanted | BeginSeqNo | EndSeqNo |
|---|---|---|
| one message | n | n |
| a bounded range | first | last |
| **everything from here on** | first | **0** |

**`EndSeqNo=0` means infinity.** It is not a placeholder or a missing value; zero is the
protocol's way of writing "and everything after that". The specification recommends this form
for recovering from an out-of-sequence condition, because it is robust when both sides are
trying to recover at once — a bounded request can be overtaken by new messages and need
re-asking.

This is the detail most worth remembering, because a request for `100` to `0` looks malformed
if you do not know the convention, and a great deal of engine behaviour depends on it.

---

## Answering: resend, or fill the gap

The side that receives a `ResendRequest` has to account for **every** number in the range. It
cannot skip one silently, because the asker is counting. But it does not have to *resend* them
all. There are two ways to account for a number, and choosing correctly is the whole of the
protocol here.

### Resending a real message

Send the original message again, with:

- **`PossDupFlag` (tag 43) = `Y`** — "you may have seen this before". This is what makes a
  lower-than-expected number acceptable rather than a fatal error.
- **`OrigSendingTime` (tag 122)** — the time the message was *originally* sent. `SendingTime`
  (tag 52) is updated to now, so without tag 122 the receiver cannot tell when the event
  actually happened. It is required whenever `PossDupFlag=Y` and is the field implementations
  most often forget.
- The **same `MsgSeqNum`** it had the first time. A resent message keeps its original number.

### Filling the gap: SequenceReset-GapFill (35=4)

Some messages should not be resent. A Heartbeat from ten minutes ago is meaningless now, and
resending it tells the member nothing. The specification says administrative messages are
replaced rather than retransmitted.

But their numbers still have to be accounted for, or the member is left waiting. So the sender
emits a `SequenceReset` with:

- **`GapFillFlag` (tag 123) = `Y`**
- **`MsgSeqNum`** set to the first number being skipped
- **`NewSeqNo` (tag 36)** set to the next number the member should expect *after* the skip

Read it as: "numbers 105 to 109 were nothing you need; carry on from 110."

A reply to a resend request is therefore usually a mixture — real application messages resent
with `PossDupFlag=Y`, interleaved with gap-fills covering the administrative stretches between
them.

### The other SequenceReset: Reset mode

`SequenceReset` with `GapFillFlag=N` or absent does something different. It says "forget the
sequence, start counting from `NewSeqNo`", and the receiver accepts it regardless of what
number the reset itself carries.

It resolves any disagreement at once, by abandoning every message in between. Nothing records
what was in them. The specification restricts it to disaster recovery, when gap-fill cannot
work. **Using it to get past an awkward gap discards execution reports**, which for a venue
means a member never learning its order filled.

---

## A worked example

The venue has sent up to 104. The connection drops. During the outage the venue tries to send:

| number | message |
|---|---|
| 105 | Heartbeat |
| 106 | Heartbeat |
| 107 | ExecutionReport — order filled |
| 108 | Heartbeat |
| 109 | ExecutionReport — order cancelled |

The member reconnects and receives 110. It expected 105, so it sends
`ResendRequest BeginSeqNo=105 EndSeqNo=0`.

A correct answer is four messages:

| sent | what it is |
|---|---|
| `SequenceReset` MsgSeqNum=105, GapFillFlag=Y, NewSeqNo=107 | skips the two heartbeats |
| `ExecutionReport` MsgSeqNum=107, PossDupFlag=Y, OrigSendingTime=… | the fill, resent |
| `SequenceReset` MsgSeqNum=108, GapFillFlag=Y, NewSeqNo=109 | skips one heartbeat |
| `ExecutionReport` MsgSeqNum=109, PossDupFlag=Y, OrigSendingTime=… | the cancel, resent |

The member ends expecting 110, which it already holds, and both business events reached it.

Compare a single `SequenceReset MsgSeqNum=105 GapFillFlag=Y NewSeqNo=110` covering the whole
range. The session recovers, the numbering is consistent, and nothing appears wrong. The member
never learns its order filled. Nothing on the venue side reports this.

---

## What this venue does

`FixSessionLayer::on_resend_request`, in the session layer the FIX gateway shares with the drop copy service
([session_layer.md](session_layer.md)), and `FixOrderGatewayThread::start_resend`, which asks the sequencer for the
reports.

**The reports come from the sequencer's WAL, not from the gateway.** A gateway keeps no record
of what it has sent, and after a failover the reports in question may have been sent by a
different gateway instance entirely — so a gateway-local replay buffer would be empty in
exactly the case that matters. The WAL has every report stamped with the session it belongs to,
so the gateway asks the sequencer for that session's slice and replays it.

**Real reports are resent, not gap-filled.** This is the important half of the worked example
above: application messages go back with `PossDupFlag=Y` and `OrigSendingTime`. Answering every
request with one blanket gap-fill would keep the session in step while the member never learned
its orders had filled.

**The venue knows which numbers held reports, and gap-fills the rest where they stand.** The WAL
holds execution reports and nothing else, so every number in a range that held a Logon, a heartbeat
or a reject cannot be produced again and must be skipped. The gateway records the outbound number
each report goes out on, and that record travels through the sequencer's session state so it
survives the gateway that made it. During a replay, a run of numbers the record does not cover is
skipped with one `SequenceReset-GapFill` before the next report is placed — not only at the end.

Without that record, the only choice would be to fill every number in the range with a report,
which would send some numbers out twice carrying two different messages and leave the member's
expected number ahead of the venue's. See [Resend provenance](../availability/resend_provenance.md),
and [Session binding](../availability/session_binding.md) for the protocol that carries the record.

**`PossDupFlag` is scoped to the gap the member asked about.** A WAL slice can run past the
requested range, and reports beyond it were never sent — marking those as possible duplicates
would invite the member to discard news it is seeing for the first time. The code sets the flag
only below the resume point.

**A second ResendRequest during a replay is ignored** rather than restarting it, which would
re-issue numbers the first pass is still consuming.

---

## HA and the FIX session layer are separate mechanisms

Worth stating plainly, because the two touch the same session and are easy to conflate.

**FIX sequence numbers exist to recover from message loss on a session.** They are not a
failover mechanism and know nothing about one. A member counts what it receives and asks for
what it missed; that is all.

**HA exists to keep the venue serving when a process or machine dies.** It knows nothing about
FIX.

The rule that follows: **HA must be invisible to the FIX session layer.** A member reconnecting
after a failover must see an ordinary session that continued — the numbering carries on from
where it was, the gap is a normal gap, and a normal ResendRequest fills it. The member must not
have to know a failover happened, because nothing in FIX gives it a way to be told.

This constrains the HA design rather than the other way round:

- **Outbound numbering continues across a failover.** A promoted gateway resumes the session's
  numbering. If it restarted at 1 the member would see a large backwards jump, which is a
  session-fatal error.
- **The reports have to come from somewhere that survives.** A gateway holds no record of what
  it sent, and after a failover the reports may have been sent by a different instance. This is
  why the resend is served from the sequencer's WAL.
- **Two instances must never send to the same session at once.** Duplicate sequence numbers
  from separate senders is a state FIX has no way to describe, let alone recover from. This is
  what the arbiter and the epoch are for.

One asymmetry is worth knowing. FIX's duplicate handling covers *retransmission* — the same
message sent again with `PossDupFlag=Y`. It does not cover *reprocessing*: if HA were to replay
a report that had already been delivered, under a new sequence number, the member has no way to
recognise it as the same business event. Delivering each report once is the venue's
responsibility and not something the session layer can rescue.

---

## The three places it is easiest to get wrong

The venue follows the specification on each of these. They are listed because each is easy to get
wrong, and because getting one wrong leaves a session that looks healthy.

### 1. Inbound sequence numbers

The venue keeps an expected-inbound number per session, checks every inbound message against it,
and acts: above, it asks for the missing range once and processes nothing past the gap; below and
marked as a possible duplicate, it discards the message; below and unmarked, it ends the session; a
message with no sequence number at all is rejected without moving the counter. The number survives
a gateway failover, resumed deliberately **low** — the opposite of the outbound one, because
expecting too high a number from a member disconnects one that has done nothing wrong.

Without this a member could lose an order with neither side noticing, which is what the numbering
exists to prevent. See [Inbound sequence checking](inbound_sequence_checking.md) and BUG-0038.

### 2. `PossDupFlag` on inbound messages

A number below what the venue expects, marked `PossDupFlag=Y`, is a retransmission of something
already processed and is discarded silently. The same number **unmarked** is the serious error the
specification calls it. And a marked message whose number *equals* what the venue expects is
processed, because it is filling a genuine gap and is new to the venue.

Not reading the flag would forward a member's legitimate retransmission as a new order, leaving the
matching engine's duplicate-`ClOrdID` rejection as the only thing stopping it — the application
layer catching a session-layer failure. Measured under load, that produced 132,000 warnings in one
run.

### 3. `EndSeqNo` on a ResendRequest

A non-zero bound falling inside what the session has sent is honoured: it limits both the reports
asked of the sequencer and the numbers replayed into. `EndSeqNo=0` runs to the head of the stream.

Honouring the bound is not enough on its own. The reports that come back inside it must be the
ones the member was originally sent under those numbers, not merely the right count of reports.
Asking the sequencer for "the most recent N reports" is right when the member is asking about the
tail of its stream and wrong for any other range: a member asking for numbers 100 to 149 would
receive the fifty most recent reports wearing those numbers, with the count, the bounds, the
numbering and `PossDupFlag` all correct. So the gateway names which reports it wants rather than
asking for a count (BUG-0053). See [Resend provenance](../availability/resend_provenance.md).

BUG-0038 (inbound checking) and BUG-0039 (`EndSeqNo`) are both recorded as fixed in
`docs/bug_list.md`.

---

## What is tested, and what is not

**Tested.** `ha_test.py` scenarios 22, 23 and 40 between them assert, on the member's own
received bytes rather than on a venue log line:

- that the venue continues the session's numbering across a reconnect rather than restarting it;
- that the member notices the gap and asks for the right range;
- that `PossDupFlag=Y` is set inside the requested gap and nowhere beyond it;
- that `OrigSendingTime` accompanies every resent message;
- that numbers the venue cannot replay are gap-filled where they stand rather than overwritten;
- that the range is closed so the member ends expecting the number the venue will send next;
- that **the session is still alive** after the heartbeat that follows — the one assertion the
  others cannot make between them, since every one of them can hold while the two sides walk away
  from the resend disagreeing;
- that a bounded `EndSeqNo` returns nothing outside its bounds, and that what comes back inside
  them is what the member was originally sent under those very numbers;
- that a resend **spanning a gateway failover** is answered with real reports by an instance that
  never sent them.

The last is the case the WAL-backed design was chosen for. Building that test is what turned up
BUG-0051.

Scenario 41 covers the inbound direction, driving the gateway with `scripts/fix_raw_client.py`
so that it can send numbers a well-behaved client never would. It asserts that a gap is asked
about once and nothing past it is processed, that a further message while the gap is open
provokes no second request, that filling the gap processes the orders, that a marked
retransmission is discarded with the session kept, that an unmarked low number ends the session,
and that a message with no sequence number is rejected without moving the counter.

**Still untested:**

- **A duplicate ResendRequest mid-replay**, which the code handles deliberately and nothing checks.
- **`BeginSeqNo` beyond the current outbound number**, i.e. a member asking for messages that do
  not exist.
- **A second engine.** The resend assertions in scenarios 22, 23 and 40 are made against the
  project's own member client, `python/tools/fix_file_client/fix_session_client.py`. Nothing
  checks that the venue's bytes satisfy a FIX engine written independently of the venue.

---

## Sources

- [FIXT 1.1 Session Protocol](https://www.onixs.biz/fix-dictionary/fixt1.1/section_session_protocol.html)
- [ResendRequest (35=2)](https://www.onixs.biz/fix-dictionary/latest/msgType_2_2.html)
- [SequenceReset (35=4)](https://www.onixs.biz/fix-dictionary/latest/msgtype_4_4.html)
- [FIX Session Layer, FIX Trading Community](https://www.fixtrading.org/standards/fix-session-layer-online/)
