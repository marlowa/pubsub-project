------------------------------ MODULE SharedRing ------------------------------
(***************************************************************************)
(* A specification of the ring in shared memory by which one program is to *)
(* send messages to another on the same machine, as docs/framework/        *)
(* shared_memory_between_programs.md describes, written before any code.   *)
(*                                                                         *)
(* The ring is Cells cells. A position counts cells from the start of the  *)
(* connection and never goes back; position p is in cell p % Cells. A      *)
(* message takes one or more cells, one after another. Several threads of  *)
(* the sending program write, and one thread of the other program reads.   *)
(*                                                                         *)
(* A writer: reads the reserved position, reads how far the reader has     *)
(* got, and if there is room moves the reserved position on by a compare-  *)
(* and-swap, trying again if another writer moved it first. It then copies *)
(* its message in, a cell at a time, and last of all marks it complete, by *)
(* writing the message's position into the mark of its first cell. Marks   *)
(* have places of their own, where nothing else is written. If there is no *)
(* room, it closes the connection.                                         *)
(*                                                                         *)
(* The reader: looks at the mark of the next position. If it holds that    *)
(* position, it copies the message out, a cell at a time, and then says    *)
(* how far it has read. When it is told that the connection has closed, it *)
(* goes on until the next message is not complete, and then stops.         *)
(*                                                                         *)
(* The sending program may die at any step, which stops all its writers at *)
(* once and closes the connection. Every read and write is one atomic      *)
(* step. The ordering a processor must keep is outside this specification. *)
(*                                                                         *)
(* Each of these constants is set to its other value by one configuration, *)
(* in which TLC must find the fault it makes:                              *)
(*   ReserveByCompareAndSwap = FALSE: two writers reserve the same cells.  *)
(*   CheckRoom = FALSE: a writer overwrites what has not been read.        *)
(*   MarkLast = FALSE: a message is marked before it is copied in.         *)
(*   MarkHoldsPosition = FALSE: a mark says only "complete", so that one   *)
(*     left from the last time round the ring is taken for a new one.      *)
(*   MarksApart = FALSE: marks are among the messages' bytes, so that the  *)
(*     bytes of an old message can look like a mark.                       *)
(*   ReadRestAtClose = FALSE: the reader stops as soon as it is told the   *)
(*     connection has closed.                                              *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Writers,        \* the threads that send
    Cells,          \* the cells in the ring
    Messages,       \* the messages each writer sends
    MostCells,      \* the most cells one message takes
    ReserveByCompareAndSwap, CheckRoom, MarkLast, MarkHoldsPosition, MarksApart, ReadRestAtClose

MaxPosition == Cardinality(Writers) * Messages * MostCells
Positions == 0..MaxPosition
NoMark == 0
\* Marks hold a position plus one, so that zero is the mark of a cell never used.
MarkOf(p) == IF MarkHoldsPosition THEN p + 1 ELSE 1
NoCell == <<"none", 0, 0, 0>>

VARIABLES
    reserved,   \* the position the next message is to start at
    cell,       \* what each cell holds: the writer, the message's number, which cell of it this is, and its length in cells
    mark,       \* each cell's mark
    readTo,     \* how far the reader says it has read
    closed,     \* the connection has closed
    dead,       \* the sending program has died
    wpc, sent, size, sawReserved, start, copied,   \* each writer
    rpc, taking, sawClosed, received,                       \* the reader
    order,      \* for checking only: the messages in the order their room was reserved
    dueAtClose  \* for checking only: how many messages the reader must have received by the time it stops

vars == <<reserved, cell, mark, readTo, closed, dead, wpc, sent, size, sawReserved, start, copied,
          rpc, taking, sawClosed, received, order, dueAtClose>>
writerVars == <<wpc, sent, size, sawReserved, start, copied>>
readerVars == <<rpc, taking, sawClosed, received>>

Init ==
    /\ reserved = 0
    /\ cell = [c \in 0..(Cells - 1) |-> NoCell]
    /\ mark = [c \in 0..(Cells - 1) |-> NoMark]
    /\ readTo = 0
    /\ closed = FALSE
    /\ dead = FALSE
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
(* For checking: a message is <<writer, number, cells>> in order.          *)
(* It is complete once its writer has copied it all and marked it. How     *)
(* many messages from the first are complete with none missing.            *)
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
    /\ wpc[w] = "idle" /\ sent[w] < Messages
    /\ \E k \in 1..MostCells : size' = [size EXCEPT ![w] = k]
    /\ sawReserved' = [sawReserved EXCEPT ![w] = reserved]
    /\ wpc' = [wpc EXCEPT ![w] = "room"]
    /\ UNCHANGED <<reserved, cell, mark, closed, sent, start, copied, order, dueAtClose>>

Room(w) ==
    /\ wpc[w] = "room"
    /\ IF CheckRoom /\ sawReserved[w] + size[w] > readTo + Cells
       THEN /\ Close
            /\ wpc' = [wpc EXCEPT ![w] = "stopped"]
       ELSE /\ wpc' = [wpc EXCEPT ![w] = "reserve"]
            /\ UNCHANGED <<closed, dueAtClose>>
    /\ UNCHANGED <<reserved, cell, mark, sent, size, sawReserved, start, copied, order>>

Reserve(w) ==
    /\ wpc[w] = "reserve"
    /\ IF ~ReserveByCompareAndSwap \/ reserved = sawReserved[w]
       THEN /\ reserved' = sawReserved[w] + size[w]
            /\ start' = [start EXCEPT ![w] = sawReserved[w]]
            /\ copied' = [copied EXCEPT ![w] = 0]
            /\ order' = Append(order, <<w, sent[w] + 1, size[w]>>)
            /\ wpc' = [wpc EXCEPT ![w] = IF MarkLast THEN "copy" ELSE "mark"]
            /\ UNCHANGED sawReserved
       ELSE /\ sawReserved' = [sawReserved EXCEPT ![w] = reserved]
            /\ wpc' = [wpc EXCEPT ![w] = "room"]
            /\ UNCHANGED <<reserved, start, copied, order>>
    /\ UNCHANGED <<cell, mark, closed, sent, size, dueAtClose>>

\* With the marks among the messages, the bytes written may be any, and so may be the very ones that would mark this cell
\* complete the next time round.
Copy(w) ==
    /\ wpc[w] = "copy"
    /\ LET p == start[w] + copied[w]
           c == p % Cells IN
       /\ cell' = [cell EXCEPT ![c] = <<w, sent[w] + 1, copied[w] + 1, size[w]>>]
       /\ IF MarksApart \/ copied[w] = 0 THEN UNCHANGED mark ELSE mark' = [mark EXCEPT ![c] = MarkOf(p + Cells)]
    /\ copied' = [copied EXCEPT ![w] = @ + 1]
    /\ IF copied[w] + 1 < size[w]
       THEN UNCHANGED <<wpc, sent>>
       ELSE IF MarkLast
            THEN wpc' = [wpc EXCEPT ![w] = "mark"] /\ UNCHANGED sent
            ELSE wpc' = [wpc EXCEPT ![w] = "idle"] /\ sent' = [sent EXCEPT ![w] = @ + 1]
    /\ UNCHANGED <<reserved, closed, size, sawReserved, start, order, dueAtClose>>

Mark(w) ==
    /\ wpc[w] = "mark"
    /\ mark' = [mark EXCEPT ![start[w] % Cells] = MarkOf(start[w])]
    /\ IF MarkLast
       THEN wpc' = [wpc EXCEPT ![w] = "idle"] /\ sent' = [sent EXCEPT ![w] = @ + 1]
       ELSE wpc' = [wpc EXCEPT ![w] = "copy"] /\ UNCHANGED sent
    /\ UNCHANGED <<reserved, cell, closed, size, sawReserved, start, copied, order, dueAtClose>>

Writer(w) ==
    /\ ~dead
    /\ Begin(w) \/ Room(w) \/ Reserve(w) \/ Copy(w) \/ Mark(w)
    /\ UNCHANGED <<readTo, dead>> /\ UNCHANGED readerVars

Die ==
    /\ ~dead
    /\ dead' = TRUE
    /\ Close
    /\ UNCHANGED <<reserved, cell, mark, readTo, order>> /\ UNCHANGED writerVars /\ UNCHANGED readerVars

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
    /\ IF mark[readTo % Cells] = MarkOf(readTo)
       THEN rpc' = "take" /\ taking' = <<>>
       ELSE /\ sawClosed          \* otherwise it would only look again
            /\ rpc' = "stopped" /\ UNCHANGED taking
    /\ UNCHANGED <<readTo, sawClosed, received>>

\* The first cell says how long the message is.
Take ==
    /\ rpc = "take"
    /\ LET got == Append(taking, cell[(readTo + Len(taking)) % Cells])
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
    /\ UNCHANGED <<reserved, cell, mark, closed, dead, order, dueAtClose>> /\ UNCHANGED writerVars

Next == (\E w \in Writers : Writer(w)) \/ Die \/ Reader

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
