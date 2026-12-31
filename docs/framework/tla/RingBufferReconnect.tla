------------------------- MODULE RingBufferReconnect -------------------------
(***************************************************************************)
(* Losing a connection through shared memory and making another. A sender  *)
(* sends the records of its WAL, numbered from 1; a receiver applies them, *)
(* and on each new connection asks for those after the last it applied.    *)
(* The adversary may close a connection at any step, make the next one     *)
(* before either program has learnt of the close, give a program the news  *)
(* of the old connection's loss and of the new connection in either order, *)
(* and hold the sender up in the middle of copying a record, for as long   *)
(* as it likes, while all of that happens.                                 *)
(*                                                                         *)
(* It may also damage a record that has been written and not yet taken, at *)
(* any moment, before the connection closes or after it. The receiver      *)
(* finds the damage by the check value when it comes to that record. It    *)
(* then takes nothing more from that connection, and closes it.            *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets
CONSTANTS Records, Connections,
    OwnMemory,       \* TRUE: each connection has memory of its own. FALSE: the fault of using the same again
    LastReleases,    \* TRUE: memory goes when the last to use it lets go. FALSE: the fault of releasing it at the close
    ShareFromMaking, \* TRUE: both programs hold the memory from when the connection is made. FALSE: the fault of holding it only once a thread is told
    Damages,         \* how many records the adversary may damage
    CloseAtDamage,   \* TRUE: a damaged record closes the connection. FALSE: the fault of stepping over it and going on
    LeaveOldAtNew    \* TRUE: told of a new connection, the receiver reads the old one to its end first and never again. FALSE: the fault of going on with both
Conns == 1..Connections
VARIABLES
    made, open,        \* connections made; those not closed
    memory,            \* memory[c]: the records written, in order
    asked,             \* asked[c]: the first record the receiver asked for on c, or 0
    sConn, sNext, sCopy, sKnowsLost, sHolds,    \* the sender
    rReads, rAt, rKnows, rHolds, applied,       \* the receiver: connections it reads, how far, those it has been told of
    damaged,           \* records damaged so far
    released, crashed
vars == <<made, open, memory, asked, sConn, sNext, sCopy, sKnowsLost, sHolds, rReads, rAt, rKnows, rHolds, applied, damaged, released, crashed>>
M(c) == IF OwnMemory THEN c ELSE 1
Init ==
    /\ made = 1 /\ open = {1} /\ memory = [c \in Conns |-> <<>>] /\ asked = [c \in Conns |-> 0]
    /\ sConn = 1 /\ sNext = 0 /\ sCopy = 0 /\ sKnowsLost = {} /\ sHolds = {1}
    /\ rReads = {} /\ rAt = [c \in Conns |-> 0] /\ rKnows = {} /\ rHolds = (IF ShareFromMaking THEN {1} ELSE {}) /\ applied = <<>>
    /\ damaged = 0 /\ released = {} /\ crashed = FALSE
Close == \* the reactor threads see it; the threads that use the memory are told later
    /\ \E c \in open :
        /\ c < Connections
        /\ open' = open \ {c}
        /\ released' = IF LastReleases THEN released ELSE released \cup {c}
    /\ UNCHANGED <<damaged, made, memory, asked, sConn, sNext, sCopy, sKnowsLost, sHolds, rReads, rAt, rKnows, rHolds, applied, crashed>>
\* A damaged record is shown as 0, which no record is. It is not the last connection, so that there is another to ask again on.
Damage ==
    /\ damaged < Damages /\ damaged' = damaged + 1
    /\ \E c \in 1..made : \E i \in (rAt[c] + 1)..Len(memory[M(c)]) :
        /\ c < Connections /\ memory[M(c)][i] # 0
        /\ memory' = [memory EXCEPT ![M(c)][i] = 0]
    /\ UNCHANGED <<made, open, asked, sConn, sNext, sCopy, sKnowsLost, sHolds, rReads, rAt, rKnows, rHolds, applied, released, crashed>>
Make ==
    /\ open = {} /\ made < Connections /\ made' = made + 1 /\ open' = {made + 1}
    /\ sHolds' = IF ShareFromMaking THEN sHolds \cup {made + 1} ELSE sHolds
    /\ rHolds' = IF ShareFromMaking THEN rHolds \cup {made + 1} ELSE rHolds
    /\ UNCHANGED <<damaged, memory, asked, sConn, sNext, sCopy, sKnowsLost, rReads, rAt, rKnows, applied, released, crashed>>
\* ---- The sender: one connection at a time, told of the loss before it takes up the next.
SStart == \* answers the request it was sent on this connection
    /\ sConn # 0 /\ sNext = 0 /\ asked[sConn] # 0 /\ sNext' = asked[sConn]
    /\ UNCHANGED <<damaged, made, open, memory, asked, sConn, sCopy, sKnowsLost, sHolds, rReads, rAt, rKnows, rHolds, applied, released, crashed>>
SBegin ==
    /\ sConn # 0 /\ sNext # 0 /\ sNext <= Records /\ sCopy = 0 /\ sCopy' = sNext
    /\ UNCHANGED <<damaged, made, open, memory, asked, sConn, sNext, sKnowsLost, sHolds, rReads, rAt, rKnows, rHolds, applied, released, crashed>>
SFinish ==
    /\ sCopy # 0 /\ sCopy' = 0 /\ sNext' = sNext + 1
    /\ crashed' = (crashed \/ sConn \in released)
    /\ memory' = [memory EXCEPT ![M(sConn)] = Append(@, sCopy)]
    /\ UNCHANGED <<damaged, made, open, asked, sConn, sKnowsLost, sHolds, rReads, rAt, rKnows, rHolds, applied, released>>
SLost ==
    /\ sConn # 0 /\ sConn \notin open /\ sCopy = 0
    /\ sHolds' = sHolds \ {sConn} /\ sConn' = 0 /\ sNext' = 0 /\ sKnowsLost' = sKnowsLost \cup {sConn}
    /\ released' = IF sConn \in rHolds THEN released ELSE released \cup {sConn}
    /\ UNCHANGED <<damaged, made, open, memory, asked, sCopy, rReads, rAt, rKnows, rHolds, applied, crashed>>
SNew ==
    /\ sConn = 0 /\ made \notin sKnowsLost /\ sConn' = made /\ sHolds' = {made}
    /\ released' = released \cup {c \in sHolds \ {made} : c \notin rHolds}
    /\ UNCHANGED <<damaged, made, open, memory, asked, sNext, sCopy, sKnowsLost, rReads, rAt, rKnows, rHolds, applied, crashed>>
\* ---- The receiver.
Unread(c) == rAt[c] < Len(memory[M(c)])
NextRecord(c) == memory[M(c)][rAt[c] + 1]
RNew == \* in any order with the news of the loss
    /\ \E c \in 1..made :
        /\ c \notin rKnows /\ rKnows' = rKnows \cup {c}
        /\ \A d \in 1..(c - 1) : d \in rKnows
        /\ LeaveOldAtNew => \A d \in rReads : ~Unread(d)
        /\ rReads' = IF LeaveOldAtNew THEN {c} ELSE rReads \cup {c}
        /\ rHolds' = IF LeaveOldAtNew THEN {d \in rHolds : d > c} \cup {c} ELSE rHolds \cup {c}
        /\ rAt' = [rAt EXCEPT ![c] = IF OwnMemory THEN 0 ELSE Len(memory[1])]
        /\ asked' = [asked EXCEPT ![c] = Len(applied) + 1]
        /\ released' = released \cup {d \in rHolds \ rHolds' : d \notin sHolds}
    /\ UNCHANGED <<damaged, made, open, memory, sConn, sNext, sCopy, sKnowsLost, sHolds, applied, crashed>>
RTake ==
    /\ \E c \in rReads :
        /\ Unread(c) /\ (NextRecord(c) = 0 => ~CloseAtDamage)
        /\ crashed' = (crashed \/ c \in released)
        /\ applied' = IF NextRecord(c) = 0 THEN applied ELSE Append(applied, NextRecord(c))
        /\ rAt' = [rAt EXCEPT ![c] = @ + 1]
    /\ UNCHANGED <<damaged, made, open, memory, asked, sConn, sNext, sCopy, sKnowsLost, sHolds, rReads, rKnows, rHolds, released>>
RRefuse == \* finds the damage, closes the connection if it is not closed already, and lets go
    /\ CloseAtDamage
    /\ \E c \in rReads :
        /\ Unread(c) /\ NextRecord(c) = 0
        /\ crashed' = (crashed \/ c \in released)
        /\ open' = open \ {c} /\ rReads' = rReads \ {c} /\ rHolds' = rHolds \ {c}
        /\ released' = IF c \in sHolds THEN released ELSE released \cup {c}
    /\ UNCHANGED <<damaged, made, memory, asked, sConn, sNext, sCopy, sKnowsLost, sHolds, rAt, rKnows, applied>>
RLost == \* reads what is there, then lets go
    /\ \E c \in rReads :
        /\ c \notin open /\ ~Unread(c)
        /\ rReads' = rReads \ {c} /\ rHolds' = rHolds \ {c}
        /\ released' = IF c \in sHolds THEN released ELSE released \cup {c}
    /\ UNCHANGED <<damaged, made, open, memory, asked, sConn, sNext, sCopy, sKnowsLost, sHolds, rAt, rKnows, applied, crashed>>
Sender == SStart \/ SBegin \/ SFinish \/ SLost \/ SNew
Receiver == RNew \/ RTake \/ RRefuse \/ RLost
Next == Close \/ Damage \/ Make \/ Sender \/ Receiver
Spec == Init /\ [][Next]_vars /\ WF_vars(Make) /\ WF_vars(Sender) /\ WF_vars(RNew) /\ WF_vars(RTake) /\ WF_vars(RRefuse) /\ WF_vars(RLost)
NeverUsedAfterRelease == ~crashed
EachRecordOnceInOrder == \A i \in 1..Len(applied) : applied[i] = i
AllAppliedInTheEnd == <>[](Len(applied) = Records)
OldMemoryGoes == <>[](\A c \in 1..made : c \in open \/ c \in released)
=============================================================================
