--------------------------- MODULE RingBufferDamage ---------------------------
(***************************************************************************)
(* A faulty program writes any value over one part of the shared memory,   *)
(* at any moment: a mark, a length, a check value, the content of a slot,  *)
(* the published reserved position, or the reader's position. What must    *)
(* hold: no impossible                                                     *)
(* length is used; every message handed on is the next one, whole; and the *)
(* connection never stops without anyone noticing, so in the end every     *)
(* message has been received or the connection has been closed.            *)
(*                                                                         *)
(* A slot's content is the number of the message it belongs to, and        *)
(* damaged content is 99. A check value holds the position, the length and *)
(* the content it was worked out from.                                     *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets
CONSTANTS Slots, Messages, MostSlots, Damages,
    CheckLength,      \* the reader refuses a header whose length is impossible
    CheckHeader,      \* the reader refuses a message whose check value does not come from its position and length
    CheckContent,     \* nor from its content
    CheckLaterMark,   \* the reader refuses a mark later than the one it waits for
    CheckAfterCopy,   \* after copying a message out, the reader refuses it if its slots have been reserved again
    CheckPosition,    \* the sender refuses a reader's position that goes back or is past what it has reserved
    OwnPosition,      \* the sender reserves from a position in its own memory, and only publishes a copy
    WriterWaits,      \* a writer that finds the ring buffer full waits for room. FALSE: it closes the connection
    CheckOwnPosition, \* the reader, finding no message, looks whether the position it published is still its own
    TimeLimit         \* the reader closes when a reserved message is still not complete after a time
Max == Messages * MostSlots + 1
I == 0..(Slots - 1)
Lengths == 0..(MostSlots + 1)
Damaged == 99
None == <<99, 99, 99>>   \* a check value that comes from no message
VARIABLES mark, length, check, body, published, readTo, own, sentCount, lastRead, wpc, size, pos,
          next, count, rpc, len, sum, first, closed, left, impossible, wrong
memory == <<mark, length, check, body>>
reader == <<next, count, rpc, len, sum, first, impossible, wrong>>
writer == <<own, sentCount, lastRead, wpc, size, pos>>
vars == <<memory, published, readTo, writer, reader, closed, left>>
Idx(p) == p % Slots
Init ==
    /\ mark = [i \in I |-> 0] /\ length = [i \in I |-> 0] /\ check = [i \in I |-> None] /\ body = [i \in I |-> 0]
    /\ published = 0 /\ readTo = 0 /\ own = 0 /\ sentCount = 0 /\ lastRead = 0 /\ wpc = "idle" /\ size = 1 /\ pos = 0
    /\ next = 0 /\ count = 0 /\ rpc = "look" /\ len = 0 /\ sum = None /\ first = 0
    /\ closed = FALSE /\ left = Damages /\ impossible = FALSE /\ wrong = FALSE
WBegin ==
    /\ ~closed /\ wpc = "idle" /\ sentCount < Messages /\ \E k \in 1..MostSlots : size' = k
    /\ wpc' = "room" /\ UNCHANGED <<memory, published, readTo, own, sentCount, lastRead, pos, reader, closed, left>>
Base == IF OwnPosition THEN own ELSE published
WRoom ==
    /\ ~closed /\ wpc = "room"
    /\ (WriterWaits /\ Base + size > readTo + Slots) => (CheckPosition /\ (readTo < lastRead \/ readTo > Base))
    /\ IF (CheckPosition /\ (readTo < lastRead \/ readTo > Base)) \/ Base + size > readTo + Slots
       THEN closed' = TRUE /\ UNCHANGED <<wpc, lastRead, own, published, pos>>
       ELSE wpc' = "body" /\ lastRead' = readTo /\ pos' = Base /\ own' = Base + size /\ published' = Base + size /\ UNCHANGED closed
    /\ UNCHANGED <<memory, readTo, sentCount, size, reader, left>>
WBody ==
    /\ ~closed /\ wpc = "body" /\ wpc' = "header"
    /\ body' = [i \in I |-> IF \E j \in 0..(size - 1) : Idx(pos + j) = i THEN sentCount + 1 ELSE body[i]]
    /\ UNCHANGED <<mark, length, check, published, readTo, own, sentCount, lastRead, size, pos, reader, closed, left>>
WHeader ==
    /\ ~closed /\ wpc = "header" /\ wpc' = "mark"
    /\ length' = [length EXCEPT ![Idx(pos)] = size] /\ check' = [check EXCEPT ![Idx(pos)] = <<pos, size, sentCount + 1>>]
    /\ UNCHANGED <<mark, body, published, readTo, own, sentCount, lastRead, size, pos, reader, closed, left>>
WMark ==
    /\ ~closed /\ wpc = "mark" /\ wpc' = "idle" /\ sentCount' = sentCount + 1 /\ mark' = [mark EXCEPT ![Idx(pos)] = pos + 1]
    /\ UNCHANGED <<length, check, body, published, readTo, own, lastRead, size, pos, reader, closed, left>>
RLook ==
    /\ ~closed /\ rpc = "look"
    /\ \/ mark[Idx(next)] = next + 1 /\ rpc' = "header" /\ UNCHANGED closed
       \/ mark[Idx(next)] > next + 1 /\ CheckLaterMark /\ closed' = TRUE /\ UNCHANGED rpc
       \/ mark[Idx(next)] # next + 1 /\ CheckOwnPosition /\ readTo # next /\ closed' = TRUE /\ UNCHANGED rpc
    /\ UNCHANGED <<memory, published, readTo, writer, next, count, len, sum, first, impossible, wrong, left>>
\* A limit far longer than a copy takes, so it never passes while the sender is part-way through a message.
RTimeLimit ==
    /\ ~closed /\ TimeLimit /\ rpc = "look" /\ mark[Idx(next)] # next + 1 /\ published # next /\ wpc \in {"idle", "room"}
    /\ closed' = TRUE /\ UNCHANGED <<memory, published, readTo, writer, reader, left>>
RHeader == \* read once, into the reader's own memory; the copying of the content begins
    /\ ~closed /\ rpc = "header" /\ len' = length[Idx(next)] /\ sum' = check[Idx(next)] /\ first' = body[Idx(next)]
    /\ IF CheckLength /\ (len' < 1 \/ len' > MostSlots)
       THEN closed' = TRUE /\ UNCHANGED <<rpc, impossible>>
       ELSE rpc' = "copy" /\ impossible' = (impossible \/ len' < 1 \/ len' > MostSlots) /\ UNCHANGED closed
    /\ UNCHANGED <<memory, published, readTo, writer, next, count, wrong, left>>
RCopy == \* the copying ends; wrong: what was copied is not all of the message due next
    /\ ~closed /\ rpc = "copy"
    /\ IF \/ CheckAfterCopy /\ published > next + Slots
          \/ CheckHeader /\ <<sum[1], sum[2]>> # <<next, len>>
          \/ CheckContent /\ (first # sum[3] \/ \E j \in 1..(len - 1) : j < Slots /\ body[Idx(next + j)] # sum[3])
       THEN closed' = TRUE /\ UNCHANGED <<next, count, rpc, readTo, wrong>>
       ELSE /\ next' = next + len /\ readTo' = next + len /\ count' = count + 1 /\ rpc' = "look" /\ UNCHANGED closed
            /\ wrong' = (wrong \/ first # count + 1 \/ \E j \in 1..(len - 1) : j < Slots /\ body[Idx(next + j)] # count + 1)
    /\ UNCHANGED <<memory, published, writer, len, sum, first, impossible, left>>
Damage ==
    /\ ~closed /\ left > 0 /\ left' = left - 1
    /\ \/ \E i \in I, v \in 0..Max : mark' = [mark EXCEPT ![i] = v] /\ UNCHANGED <<length, check, body, published, readTo>>
       \/ \E i \in I, v \in Lengths : length' = [length EXCEPT ![i] = v] /\ UNCHANGED <<mark, check, body, published, readTo>>
       \/ \E i \in I : check' = [check EXCEPT ![i] = None] /\ UNCHANGED <<mark, length, body, published, readTo>>
       \/ \E i \in I : body' = [body EXCEPT ![i] = Damaged] /\ UNCHANGED <<mark, length, check, published, readTo>>
       \/ \E v \in 0..Max : published' = v /\ UNCHANGED <<mark, length, check, body, readTo>>
       \/ \E v \in 0..Max : readTo' = v /\ UNCHANGED <<mark, length, check, body, published>>
    /\ UNCHANGED <<writer, reader, closed>>
WriterStep == WBegin \/ WRoom \/ WBody \/ WHeader \/ WMark
ReaderStep == RLook \/ RHeader \/ RCopy
Next == WriterStep \/ ReaderStep \/ RTimeLimit \/ Damage
Spec == Init /\ [][Next]_vars /\ WF_vars(WriterStep) /\ WF_vars(ReaderStep) /\ WF_vars(RTimeLimit)
NothingImpossibleUsed == ~impossible
EveryMessageNextAndWhole == ~wrong
NeverStopsUnnoticed == <>(closed \/ count >= Messages)
=============================================================================
