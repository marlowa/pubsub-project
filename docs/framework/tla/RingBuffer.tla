------------------------------ MODULE RingBuffer ------------------------------
(***************************************************************************)
(* A specification of the ring buffer in shared memory by which one        *)
(* program is to send messages to another on the same machine, as          *)
(* docs/framework/shared_memory_between_programs.md describes, written     *)
(* before any code.                                                        *)
(*                                                                         *)
(* The ring buffer is Slots slots. A position counts slots from the start  *)
(* of the connection and never goes back; position p is in slot p % Slots. *)
(* A message takes one or more slots, one after another. One thread of the *)
(* sending program at a time writes, and hands the writing over to         *)
(* another between two messages. One thread of the other program reads.    *)
(*                                                                         *)
(* A writer: reads the reserved position, reads how far the reader has     *)
(* got, and if there is room moves the reserved position on. It then       *)
(* copies its message in, a slot at a time, and last of all marks it       *)
(* complete, by writing the message's position into the mark of its first  *)
(* slot. Marks have places of their own, where nothing else is written. If *)
(* there is no room, it closes the connection.                             *)
(*                                                                         *)
(* The reader: looks at the mark of the next position. If it holds that    *)
(* position, it copies the message out, a slot at a time, and then says    *)
(* how far it has read. When it is told that the connection has closed, it *)
(* goes on until the next message is not complete, and then stops.         *)
(*                                                                         *)
(* The sending program may die at any step, which stops all its writers at *)
(* once and closes the connection. Every read and write is one atomic      *)
(* step. The ordering a processor must keep is outside this specification. *)
(*                                                                         *)
(* Each of these constants is set to its other value by one configuration, *)
(* in which TLC must find the fault it makes:                              *)
(*   OneAtATime = FALSE: two threads write at once, and reserve the same   *)
(*     slots.                                                              *)
(*   CheckRoom = FALSE: a writer overwrites what has not been read.        *)
(*   MarkLast = FALSE: a message is marked before it is copied in.         *)
(*   MarkHoldsPosition = FALSE: a mark says only "complete", so that one   *)
(*     left from the last time round the ring buffer is taken for a new    *)
(*     one.                                                                *)
(*   MarksApart = FALSE: marks are among the messages' bytes, so that the  *)
(*     bytes of an old message can look like a mark.                       *)
(*   ReadRestAtClose = FALSE: the reader stops as soon as it is told the   *)
(*     connection has closed.                                              *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Writers,        \* the threads that send
    Slots,          \* the slots in the ring buffer
    Messages,       \* the messages each writer sends
    MostSlots,      \* the most slots one message takes
    OneAtATime, CheckRoom, MarkLast, MarkHoldsPosition, MarksApart, ReadRestAtClose

MaxPosition == Cardinality(Writers) * Messages * MostSlots
Positions == 0..MaxPosition
NoMark == 0
\* Marks hold a position plus one, so that zero is the mark of a slot never used.
MarkOf(p) == IF MarkHoldsPosition THEN p + 1 ELSE 1
NoSlot == <<"none", 0, 0, 0>>

VARIABLES
    reserved,   \* the position the next message is to start at
    slot,       \* what each slot holds: the writer, the message's number, which slot of it this is, and its length in slots
    mark,       \* each slot's mark
    readTo,     \* how far the reader says it has read
    closed,     \* the connection has closed
    dead,       \* the sending program has died
    owner,      \* the thread whose turn it is to write
    wpc, sent, size, sawReserved, start, copied,   \* each writer
    rpc, taking, sawClosed, received,                       \* the reader
    order,      \* for checking only: the messages in the order their room was reserved
    dueAtClose  \* for checking only: how many messages the reader must have received by the time it stops

vars == <<reserved, slot, mark, readTo, closed, dead, owner, wpc, sent, size, sawReserved, start, copied,
          rpc, taking, sawClosed, received, order, dueAtClose>>
writerVars == <<owner, wpc, sent, size, sawReserved, start, copied>>
readerVars == <<rpc, taking, sawClosed, received>>

Init ==
    /\ reserved = 0
    /\ slot = [c \in 0..(Slots - 1) |-> NoSlot]
    /\ mark = [c \in 0..(Slots - 1) |-> NoMark]
    /\ readTo = 0
    /\ closed = FALSE
    /\ dead = FALSE
    /\ owner \in Writers
    /\ wpc = [w \in Writers |-> "idle"]
    /\ sent = [w \in Writers |-> 0]
    /\ size = [w \in Writers |-> 1]
    /\ sawReserved = [w \in Writers |-> 0]
    /\ start = [w \in Writers |-> 0]
    /\ copied = [w \in Writers |-> 0]
    /\ rpc = "look"
    /\ taking = <<>>
    /\ sawClosed = FALSE
    /\ received = <<>>
    /\ order = <<>>
    /\ dueAtClose = 0

(***************************************************************************)
(* For checking: a message is <<writer, number, slots>> in order. It is    *)
(* complete once its writer has copied it all and marked it. How many      *)
(* messages from the first are complete with none missing.                 *)
(***************************************************************************)
Complete(m) == sent[m[1]] >= m[2]
RECURSIVE CompleteFrom(_)
CompleteFrom(i) == IF i > Len(order) \/ ~Complete(order[i]) THEN i - 1 ELSE CompleteFrom(i + 1)

Close ==
    /\ closed' = TRUE
    /\ dueAtClose' = IF closed THEN dueAtClose ELSE CompleteFrom(1)

(***************************************************************************)
(* A writer.                                                               *)
(***************************************************************************)
Begin(w) ==
    /\ wpc[w] = "idle" /\ sent[w] < Messages /\ (OneAtATime => owner = w)
    /\ \E k \in 1..MostSlots : size' = [size EXCEPT ![w] = k]
    /\ sawReserved' = [sawReserved EXCEPT ![w] = reserved]
    /\ wpc' = [wpc EXCEPT ![w] = "room"]
    /\ UNCHANGED <<reserved, slot, mark, closed, sent, start, copied, order, dueAtClose>>

Room(w) ==
    /\ wpc[w] = "room"
    /\ IF CheckRoom /\ sawReserved[w] + size[w] > readTo + Slots
       THEN /\ Close
            /\ wpc' = [wpc EXCEPT ![w] = "stopped"]
       ELSE /\ wpc' = [wpc EXCEPT ![w] = "reserve"]
            /\ UNCHANGED <<closed, dueAtClose>>
    /\ UNCHANGED <<reserved, slot, mark, sent, size, sawReserved, start, copied, order>>

Reserve(w) ==
    /\ wpc[w] = "reserve"
    /\ reserved' = sawReserved[w] + size[w]
    /\ start' = [start EXCEPT ![w] = sawReserved[w]]
    /\ copied' = [copied EXCEPT ![w] = 0]
    /\ order' = Append(order, <<w, sent[w] + 1, size[w]>>)
    /\ wpc' = [wpc EXCEPT ![w] = IF MarkLast THEN "copy" ELSE "mark"]
    /\ UNCHANGED <<slot, mark, closed, sent, size, sawReserved, dueAtClose>>

\* With the marks among the messages, the bytes written may be any, and so may be the very ones that would mark this slot
\* complete the next time round.
Copy(w) ==
    /\ wpc[w] = "copy"
    /\ LET p == start[w] + copied[w]
           c == p % Slots IN
       /\ slot' = [slot EXCEPT ![c] = <<w, sent[w] + 1, copied[w] + 1, size[w]>>]
       /\ IF MarksApart \/ copied[w] = 0 THEN UNCHANGED mark ELSE mark' = [mark EXCEPT ![c] = MarkOf(p + Slots)]
    /\ copied' = [copied EXCEPT ![w] = @ + 1]
    /\ IF copied[w] + 1 < size[w]
       THEN UNCHANGED <<wpc, sent>>
       ELSE IF MarkLast
            THEN wpc' = [wpc EXCEPT ![w] = "mark"] /\ UNCHANGED sent
            ELSE wpc' = [wpc EXCEPT ![w] = "idle"] /\ sent' = [sent EXCEPT ![w] = @ + 1]
    /\ UNCHANGED <<reserved, closed, size, sawReserved, start, order, dueAtClose>>

Mark(w) ==
    /\ wpc[w] = "mark"
    /\ mark' = [mark EXCEPT ![start[w] % Slots] = MarkOf(start[w])]
    /\ IF MarkLast
       THEN wpc' = [wpc EXCEPT ![w] = "idle"] /\ sent' = [sent EXCEPT ![w] = @ + 1]
       ELSE wpc' = [wpc EXCEPT ![w] = "copy"] /\ UNCHANGED sent
    /\ UNCHANGED <<reserved, slot, closed, size, sawReserved, start, copied, order, dueAtClose>>

Writer(w) ==
    /\ ~dead
    /\ Begin(w) \/ Room(w) \/ Reserve(w) \/ Copy(w) \/ Mark(w)
    /\ UNCHANGED <<readTo, dead, owner>> /\ UNCHANGED readerVars

HandOver(w) ==
    /\ ~dead /\ owner # w /\ wpc[owner] = "idle" /\ owner' = w
    /\ UNCHANGED <<reserved, slot, mark, readTo, closed, dead, wpc, sent, size, sawReserved, start, copied, order, dueAtClose>>
    /\ UNCHANGED readerVars

Die ==
    /\ ~dead
    /\ dead' = TRUE
    /\ Close
    /\ UNCHANGED <<reserved, slot, mark, readTo, order>> /\ UNCHANGED writerVars /\ UNCHANGED readerVars

(***************************************************************************)
(* The reader.                                                             *)
(***************************************************************************)
LearnClosed ==
    /\ rpc = "look" /\ closed /\ ~sawClosed
    /\ sawClosed' = TRUE
    /\ rpc' = IF ReadRestAtClose THEN "look" ELSE "stopped"
    /\ UNCHANGED <<readTo, taking, received>>

Look ==
    /\ rpc = "look"
    /\ IF mark[readTo % Slots] = MarkOf(readTo)
       THEN rpc' = "take" /\ taking' = <<>>
       ELSE /\ sawClosed          \* otherwise it would only look again
            /\ rpc' = "stopped" /\ UNCHANGED taking
    /\ UNCHANGED <<readTo, sawClosed, received>>

\* The first slot says how long the message is.
Take ==
    /\ rpc = "take"
    /\ LET got == Append(taking, slot[(readTo + Len(taking)) % Slots])
           length == got[1][4] IN
       IF Len(got) < length
       THEN taking' = got /\ UNCHANGED <<rpc, received>>
       ELSE taking' = got /\ received' = Append(received, got) /\ rpc' = "tell"
    /\ UNCHANGED <<readTo, sawClosed>>

Tell ==
    /\ rpc = "tell"
    /\ readTo' = readTo + Len(taking)
    /\ rpc' = "look"
    /\ taking' = <<>>
    /\ UNCHANGED <<sawClosed, received>>

Reader ==
    /\ LearnClosed \/ Look \/ Take \/ Tell
    /\ UNCHANGED <<reserved, slot, mark, closed, dead, order, dueAtClose>> /\ UNCHANGED writerVars

Next == (\E w \in Writers : Writer(w) \/ HandOver(w)) \/ Die \/ Reader

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* What must hold in every reachable state.                                *)
(***************************************************************************)
TypeOK ==
    /\ reserved \in Positions
    /\ readTo \in Positions
    /\ wpc \in [Writers -> {"idle", "room", "reserve", "copy", "mark", "stopped"}]
    /\ rpc \in {"look", "take", "tell", "stopped"}
    /\ Len(received) <= Cardinality(Writers) * Messages

\* Every message received is whole, and is the next in the order the room was reserved: none lost, repeated, mixed with another,
\* read before it was complete, or read out of order.
Whole(m) == [i \in 1..m[3] |-> <<m[1], m[2], i, m[3]>>]
ReceivedInOrderAndWhole ==
    /\ Len(received) <= Len(order)
    /\ \A i \in 1..Len(received) : received[i] = Whole(order[i])

\* A reader that has stopped received every message that was complete when the connection closed, up to the first that was not.
NothingCompleteLeftBehind == rpc = "stopped" => Len(received) >= dueAtClose

=============================================================================
