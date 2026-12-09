# The FIX session layer that the FIX gateway and the drop copy service share {#fix_session_layer}

This document describes `fix_session::FixSessionLayer`, the class in `applications/fix_session` that carries out the
FIXT.1.1 session layer for one connection, and the interface `fix_session::SessionLayerOwnerInterface` through which it asks
the program that uses it for what only that program knows. Two programs use it: the FIX gateway
(`applications/fix_order_gateway`) and the drop copy service (`applications/drop_copy_gateway`). The work is
[BUG-0315](../bug_list.md#bug_0315).

[sequence_numbers_and_gaps.md](sequence_numbers_and_gaps.md) explains the session layer itself: sequence numbers,
resend requests and gap fills. [inbound_sequence_checking.md](inbound_sequence_checking.md) gives the rules for
checking the numbers a member sends. This document says how the code that follows those rules is divided between the
shared class and the two programs.

## 1. Why one class

A fault in how a FIX session handles a heartbeat, a test request, a logout or a resend request should be fixed once,
not once in each program. Both programs already share the parser, the serialiser, the message types and the checks
of an inbound sequence number. The logic that uses them is what this class adds to what they share.

## 2. What the class does

One `FixSessionLayer` exists for each connection from the moment its first bytes arrive. The program that owns the
connection still reads the bytes and runs the parser, because how bytes are taken from a connection, and when reading
is paused, belongs to the program. For each message the parser accepts, the program calls `on_message`; for each it
rejects, `on_rejected_message`. The class does the rest of what the session layer requires:

- **Before the logon.** A first message that is not a Logon ends the connection, and so does a connection that sends
  no Logon within the logon timeout. A message other than a Logon that arrives while the logon is being authenticated
  also ends the connection. A second Logon on an open session is logged and ignored.
- **The Logon.** The class reads the comp id, the heartbeat interval, the Logon's own MsgSeqNum, PossDupFlag and
  ResetSeqNumFlag, and tells the program a Logon has arrived. Authenticating the comp id, and finding where its
  numbering stands, are the program's. The program then calls `open` with the numbering, or `refuse_logon` with the
  text of the Logout to send. `open` judges the Logon's number against the number expected, as
  [inbound_sequence_checking.md](inbound_sequence_checking.md) says: a number too low and not a possible duplicate
  ends the session; a number too high opens the session and then asks for what is missing. The reply carries
  ResetSeqNumFlag = Y when the Logon asked for a reset.
- **Every message after the Logon** is placed against the number expected next, before anything else is done with it.
  A message in sequence advances the number. One numbered too high asks for the missing messages once for each gap,
  and an application message that revealed or arrived inside a gap is discarded, to come again in the member's
  resend; the session-level messages are acted on even while a gap is open. A possible duplicate already processed is
  discarded. One numbered too low and not marked as a possible duplicate ends the session with a Logout. A
  SequenceReset that is not a gap fill sets the number expected next.
- **An unanswered ResendRequest** is sent again every five seconds, three times in all, and the session is ended with
  a Logout if the gap is still open after the last.
- **Heartbeats and test requests.** Once the session is open, the class counts the seconds since it last sent anything
  and since it last received anything, on a timer that fires once a second. It sends a Heartbeat when it has sent
  nothing for the heartbeat interval the Logon asked for. It sends a TestRequest when it has received nothing for that
  interval and a fifth more, and ends the session with a Logout if nothing at all arrives within a further interval.
  None of this is done while a resend is answered. A Logon asking for an interval of 0 turns heartbeats and test
  requests off.
- **Heartbeat, TestRequest and Logout from the far side.** A Heartbeat needs no answer: receiving it is enough. A
  TestRequest is answered with a Heartbeat carrying its TestReqID. A Logout is answered with a Logout and the
  connection is closed; the class records that the session ended by a Logout, which the FIX gateway reads to decide
  what happens to the member's orders.
- **A message that fails the FIX checks** on an open session is answered with a session-level Reject (MsgType 3)
  after its number has been placed. Before the session is open, or on a Logon, it ends the connection.
- **A ResendRequest from the far side.** The class works out the range to send again: from BeginSeqNo to EndSeqNo, or
  to the last number sent when EndSeqNo is 0 or beyond it. It asks the program for the messages that can be sent
  again, places each on its number with PossDupFlag = Y, and gap-fills every number that held something that cannot be
  sent again. A ResendRequest that arrives while one is being answered is ignored.
- **Every message sent while a resend is answered is held**, and sent once the resend ends, because the numbers of
  the range being resent are not free to give to anything else. This holds for the session's own messages and for any
  message the program sends through the class.

## 3. What the class asks of the program

The class never sends bytes, closes a connection, starts a timer or keeps a number in a file itself. It asks the
program, through `SessionLayerOwnerInterface`:

| What is asked | The FIX gateway | The drop copy service |
|---|---|---|
| Send these bytes on the connection | Writes them to the FIX capture, then sends them | Sends them |
| Close the connection | Asks its reactor to disconnect | Asks its reactor to disconnect |
| Start and cancel a timer | Its own timers | Its own timers |
| Note that a number has been used for a message the class sent | Nothing to do: the numbering is reported to the sequencer every interval | Writes the number to the session's file of numbers before the message is sent |
| Note the number expected next from the far side | Nothing to do, for the same reason | Writes it to the file |
| Whether the message sent on a given number can be sent again | Whether the ranges of numbers that held an execution report cover it | Whether the file says that number carried a topic record |
| Fetch the messages to send again for a range | Asks the leading sequencer for the session's reports | Subscribes to the publishers again from the first record wanted |
| A Logon has arrived | Checks how many members it serves, then authenticates the comp id with the authentication service and binds the session at the sequencer | Checks that the comp id is a drop copy session of this venue and not logged on elsewhere, then authenticates it |
| The session is open | Sends the trading session's status and asks the sequencer for reports produced while the member was away | Starts its subscription |
| The resend has ended | Sends the execution reports it held during the resend | Reads its subscription again |
| A gap in the far side's numbers has opened or closed | Sets its gauges of sessions waiting for a resend | Nothing to do |

The program writes and numbers its own application messages: the FIX gateway its execution reports and the drop copy
service its copies of them. It asks the class for the number to use with `next_outbound`, and hands the encoded bytes
back with `send_encoded`, saying which record of its own the message carried, so that a later resend can find it
again. While a resend is being answered the program does not send its own application messages; it holds them, as
both already do, and sends them when the class says the resend has ended.

If noting a number fails, which happens only when the drop copy service cannot write its file of numbers, the class
sends nothing more on that session. The drop copy service stops, as it already does in that case.

## 4. What stays in each program

**The FIX gateway** keeps everything an order entry gateway does around the session layer: the limit on how many
members one instance serves, authentication, binding the session to the sequencer and taking its numbering from
`SessionBoundAck`, reporting the numbering on `SessionSequenceUpdate` and `SessionUnbound`, the record of which
numbers held a report, asking the sequencer for a resend's reports and taking them from one sequencer only, the
reports produced while a member was away, the grace period after a disconnection, throttles, and new orders and
cancels.

**The drop copy service** keeps its configured sessions, the file of numbers, its subscriptions to the publishers, the
scope that decides which reports each session receives, and how far behind a session has fallen.

## 5. Tests

`applications/fix_session/tests/FixSessionLayerTest.cpp` drives the class through a test owner that records what it
is asked to do and fires its timers by hand: the logon and its numbering, the inbound gap and the repeated
ResendRequest, numbers too low, SequenceReset, Logout, the Reject of a malformed message, a resend with its gap fills
and the messages held during it, and heartbeats and test requests.

The two programs are tested with the class in them by their own unit tests and by the HA scenarios that log members on,
off and back on, resend, and check inbound sequence numbers: among them 21, 22, 23, 40 and 41 for the FIX gateway, and
140 to 143 for the drop copy service.
