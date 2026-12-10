# Messages that cannot be decoded {#venue_messages_that_cannot_be_decoded}

This document lists every place a component of the venue reads a message that it did not produce itself, and says
what the component does when the message cannot be decoded, is larger than the component can take, or makes the code
handling it throw an exception. It is the first step of [BUG-0327](../bug_list.md#bug_0327), which asks for a rule for
what each kind of component does in those cases. The rule is not yet decided; this document records the present
behaviour, so that the rule can be decided from the facts.

Each statement here comes from reading the code. Where a consequence has also been shown by a run, the run is named.

## 1. Why this matters

A message that fails every time it is handled is often called a poisoned message. In this venue the danger is
greater than in most systems, because a member's order is written to the WAL before any matching engine sees it.
Every component that reads the WAL meets the same record: both matching engines, the follower sequencer, a sequencer
catching up, both matching engine publishers, and, through the publishers, the drop copy gateway. If one of them
stops on the record, or waits for ever at it, it does so every time it reads the WAL again.

So the question for each place is not only whether the message is lost. It is whether the component goes on to the
next message, and whether anyone is left waiting for an answer that will never come.

## 2. The limits on a message's size

Two limits apply to a message as it travels through the venue: the largest order a gateway accepts, and the largest
message any component sends or receives. Three buffers are sized to hold the largest message, and each component checks
them against it when it starts.

| Limit | Size | Where it is set | What happens to a message over it |
|---|---|---|---|
| The largest order a gateway accepts | 32 KiB, for the order, its decoded groups, and the FIX report answering it | `fix_order_limits::max_order_message_bytes` in `applications/fix_common/FixOrderLimits.hpp` | The gateway refuses the order with a reply to the member. A gateway refuses to start with limits that would allow a larger one ([BUG-0324](../bug_list.md#bug_0324)) |
| The largest message a component sends or receives | 1 MiB, not counting the 24-byte PDU header | `ReactorConfiguration::largest_message_bytes`, one figure for each process | A send is refused to the code that asked for it: `send_pdu`, `send_pdu_payload` and `send_raw` return false, log at Error and send nothing. A received message is a protocol error: `PduParser` reports it, and that connection is closed |

| Buffer | Size | Where it is set | Checked when the component starts |
|---|---|---|---|
| Each thread's outbound slab, which a message is encoded into to be sent | 2 MiB | `ApplicationThreadConfiguration::outbound_slab_size` | It must hold the PDU header and the largest message, or the thread is not constructed |
| The reactor's inbound slab, which a message is received into | 2 MiB | `ReactorConfiguration::inbound_slab_size` | It must hold the largest message, or the reactor is not constructed |
| Each thread's decode arena, which a message's lists are decoded into | 2 MiB | `ApplicationThreadConfiguration::inbound_decode_arena_size` | It must be at least the largest message, or the thread is not constructed. A message whose lists need more fails to decode, and the component does what section 4 says for that message |

Raising the largest message from 64 KiB to 1 MiB, with the three buffers at 2 MiB, was measured on 10 December 2026
under a load of 20,000 orders: each process held about 2 MB more memory for each thread that decodes messages, almost
all of it the decode arena, which is written in full at start. A sequencer, with two such threads, held about 4 MB more.
No buffer is held for each connection: the FIX gateway's buffer for each FIX session is 16 MiB already
(`raw_buffer_capacity`), and the binary gateway receives every connection into the reactor's inbound slab.

Because the gateways refuse any order over 32 KiB, no member's order comes near the largest message.

## 3. At the edge: what members send

| Component | What it reads | What it does with a message it cannot read |
|---|---|---|
| FIX gateway and drop copy gateway, the FIX session layer (`FixParser.cpp`) | FIX messages from members and drop copy clients | A message whose checksum fails, or that is not framed as FIX, is discarded at Info, without a reply, as FIX requires. A well-framed message with no MsgType is discarded as garbled in the same way |
| FIX gateway (`FixOrderGatewayThread.cpp`) | NewOrderSingle and OrderCancelRequest | A field over its length limit, a group with too many entries, or a field the message definition does not allow, is refused with a reply naming the field ([gateway_refusals.md](gateway_refusals.md)) |
| Binary gateway (`BinaryOrderGatewayThread.cpp`) | Binary NewOrderSingle and OrderCancelRequest | A command over 32 KiB is refused with a reply. A command that cannot be decoded, or has no ClOrdID, is dropped at Info with no reply, because a refusal must name the order by its ClOrdID |
| Binary gateway | Logon | Refused with a logon reply saying it could not be decoded, logged at Info, and the connection closed |
| Binary gateway | TradingSessionStatusRequest | Dropped at Info |

The edge refuses or discards what it cannot read, and goes on to the next message. A member is never able to send a
message that stops a gateway, within the limits of section 2.

## 4. Inside the venue: messages between components

These messages are written only by the venue's own software, so one that cannot be decoded means a defect in the
software or damage on the way. Every such place logs the failure at Error and drops the message. What matters is what
the drop leaves behind.

### 4.1 Places where a dropped message leaves something waiting

| Component | Message | What is left behind |
|---|---|---|
| Sequencer | A command from a gateway (`SequencerThread::on_framework_pdu_message`) | The command is never sequenced and never answered. The gateway keeps it among the commands waiting for an answer |
| FIX gateway and binary gateway | The envelope of an execution report from the sequencer | The member is never sent the report, and the command it answers stays among those waiting for an answer, because the envelope is what names the command |
| FIX gateway | An execution report whose envelope decodes | The command the envelope names is counted as answered, so that its copy leaves the store of commands waiting for an answer. The member is sent nothing, because the report could have been an acknowledgement, a fill or a cancel, and anything sent in its place could contradict what the venue did. The Error names the comp id and the ClOrdID, so that an operator can tell the member |
| Binary gateway | An execution report whose envelope decodes | The command is counted as answered from the envelope, and the report's bytes are sent to the member as they arrived: the binary gateway does not need to decode a report to send it |
| FIX gateway and binary gateway | OrderAcceptance and CommandRefused from the sequencer | The gateway does not learn whether the venue accepts orders, or that a command was refused, so the member is not told |
| FIX gateway | SessionReplayRecord, and a replayed record that is not an execution report | That report is not replayed to the member after its session is bound again |
| FIX gateway, binary gateway, drop copy gateway | AuthenticationChallenge and AuthenticationResult (Error) | The logon waiting for it is refused when its time limit runs out, with "Authentication service timeout" in the FIX gateway and the drop copy gateway, and "authentication service did not respond" in the binary gateway |
| Authentication service | AuthenticationRequest, AuthenticationProof, and the credential changes from the administration service (Error) | No answer is sent; the gateway's logon, or the administrator's change, waits for its time limit |
| Sequencer | The operator's requests: halt, firm share change, trading phase, trading schedule, trading state query | The operator's tool is not answered |
| Drop copy gateway | An execution report read from the publishers' topic (`DropCopyThread::encode_copy`, Error) | That report is not copied to the drop copy session; the session's numbering is not affected, and the next report is copied |

### 4.2 Places where a dropped message may stop progress

| Component | Message | What happens |
|---|---|---|
| Sequencer, serving the WAL to a component that follows it or catches up from it (`ServingWalFollowers.cpp`, `PublisherRecordFromWal.hpp`, `EngineRecordFromWal.hpp`) | A record of its own WAL whose `WalRecord` envelope does not decode | The record is damaged, and the sequencer serves no follower past it: a matching engine catching up, a matching engine publisher, and the follower sequencer each stop at it. Passing over it would leave a gap in the follower's numbering, which the follower would take for records lost on the way. The sequencer logs it at Error the first time for each kind of follower, sets the gauge `sequencer_wal_damaged_record` to the record's number, and the follower does not act on what it holds until a person deals with the record ([following_the_wal.md](../availability/following_the_wal.md), section 5.3). A follower already past the record is served as usual |
| Matching engine publisher | A WAL record from the sequencer that does not decode (`MatchingEnginePublisherThread::handle_wal_record_from_sequencer`) | Not reached in practice: the sequencer checks that each record decodes before it sends it, and sends none past one that does not |
| Matching engine publisher | A TechnicalEvent in the WAL | The trading phase it enters is not recorded; the publisher goes on |
| Sequencer, reading its own WAL at start (`VenueStateFromTheWal.cpp`, Error) | TradingSchedule, FirmShareChanged, SessionEnded, SessionEndWithdrawn, CancelSessionOrders, TechnicalEvent | The sequencer goes on, without the state the record holds: for example, a cancel on disconnect is not kept, or the trading phase is not known |
| Follower sequencer | A replicated record that is not a WalRecord | The record is kept in the WAL, because replication copies its bytes, but the follower's view of the venue's state does not include it |

### 4.3 Places where the message is lost and nothing waits for it

The leases and statements between the arbiters, the witness, the sequencers, the matching engines and the
publishers (`LeaseRequest`, `LeaseGrant`, `LeaseRefusal`, `StatementHeld`, `StatementFromAnotherPair`,
`RoleAnnouncement`, `ArbiterStateRecord`); the queries and answers between a sequencer and the engines
(`EnginePosition`, `EnginePositionQuery`, `AppliedThroughQuery`, `AppliedThrough`, `EngineSettings`,
`WalFollowCaughtUp`, `VoidDeclined`); the session announcements between the gateways and the sequencer
(`SessionBound`, `SessionUnbound`, `SessionsAnnounced`, `SessionSequenceUpdate`, `SessionReplayRequest`,
`UndeliveredReportsRequest`); and the topic subscription messages (`TopicSubscribeRequest`, `TopicAck`,
`TopicSubscribeAck`). Each is dropped at Error. Leases are asked for again on a timer, and
positions and announcements are sent again when they change, so a lost one of those delays the work it belongs to.
Whether every message in this group is sent again has not been checked one by one.

### 4.4 The matching engine

A member's command that the engine cannot decode is refused with an execution report, and counts as acted on; one
of the venue's own commands is passed over at Error and counts as acted on; and a WAL record whose envelope cannot be
decoded, or whose kind no engine applies, is counted during a catch-up ([BUG-0326](../bug_list.md#bug_0326)). Both
engines of a pair do this alike, so they stay in step.

## 5. Exceptions while handling a message

`ApplicationThread::run` catches any exception that reaches it, logs it at Error, and shuts the reactor down, so
the process stops and reports that it stopped for a failure ([BUG-0278](../bug_list.md#bug_0278)). That is what
happens to an exception thrown while handling one message, in every component except these:

- The matching engine catches an exception while applying a member's command, refuses the command if it changed
  nothing, and goes on (`MatchingEngineStateMachine::after_failure`).
- The sequencer catches an exception while reading its own WAL back to find a command or the report answering it,
  and goes on as if the WAL held no such record.

A message that makes a handler throw every time it is handled therefore stops the component every time the
component meets it. If the message is in the WAL, a restarted component meets it again.

The framework itself throws in one place a message can reach: reading a WAL whose entry is not valid and is followed
by valid entries (`WalCursor`), which means the WAL is damaged and reading past the entry would skip records.

## 6. The rule

The rule is decided, and recorded in [BUG-0327](../bug_list.md#bug_0327). Every message from another part of the venue
that cannot be decoded is logged at Error, as this document describes. Every component has one largest message,
1 MiB, which the buffers of section 2 are checked against when it starts, and a message too large to send is refused to
the code that tried to send it instead of stopping the process.

## See also

- [BUG-0327](../bug_list.md#bug_0327), which this document is the first step of
- [gateway_refusals.md](gateway_refusals.md), for what a member is told about a message the venue will not process
- [drop_copy.md](drop_copy.md), for the drop copy gateway
