---------------------------- MODULE RingBufferSetUp ----------------------------
(***************************************************************************)
(* How two programs on one machine, joined by a Unix domain socket, agree  *)
(* whether their messages go through shared memory or through that socket. *)
(*                                                                         *)
(* Each program first says which run of the program it is. Shared memory    *)
(* may have failed three times between two runs, and both then use the     *)
(* socket, until either is started again. So neither makes its offer until *)
(* it knows which run the other is.                                        *)
(*                                                                         *)
(* Each program sends an offer, which carries the memory it has made for   *)
(* the messages it will send, or says that it could make none. Each looks  *)
(* at the other's offer and sends an answer: yes if it can use the memory  *)
(* and could make its own, and otherwise no. Each then knows both answers. *)
(* If both are yes the messages go through the memory. Otherwise they go   *)
(* through the socket, behind the answers. A program sends messages as     *)
(* soon as it knows both answers, though the other may not know them yet.  *)
(*                                                                         *)
(* At any step a program may die, which closes the socket, or stop for     *)
(* ever with the socket open. What was sent on the socket before it closed *)
(* is still read.                                                          *)
(*                                                                         *)
(* Each of these constants has a configuration in which TLC must find the  *)
(* fault its other value makes:                                            *)
(*   WaitForAnswer = FALSE: a program goes by its own answer alone.        *)
(*   TimeLimit = FALSE: a program waits for an offer or an answer without  *)
(*     limit.                                                              *)
(*   LetGo = FALSE: a program that uses the socket after all keeps hold of *)
(*     the memory it was offered.                                          *)
(*   ReadToEnd = FALSE: a program that finds the socket closed stops at    *)
(*     once.                                                               *)
(*   WaitForRun = FALSE: a program makes its offer without waiting to hear *)
(*     which run the other is, and goes by the failures it has counted.    *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets
CONSTANTS Messages, WaitForAnswer, TimeLimit, LetGo, ReadToEnd, WaitForRun
Programs == {"a", "b"}
Other(p) == IF p = "a" THEN "b" ELSE "a"
VARIABLES
    pc,       \* each program: "start", "told", "offered", "answered", "open", "over", "dead", "stopped"
    again,    \* the program has been started again since the other last counted a failure between them
    counted,  \* it has counted three failures, with the run of the other that it knew
    refuses,  \* it offered no memory because of those failures
    made,     \* the program could make memory
    agrees,   \* its own answer
    kind,     \* what it has settled on: "none", "memory" or "socket"
    channel,  \* channel[p]: what p has sent on the socket and the other has not read
    ring,     \* ring[p]: the messages p has put in its memory and the other has not taken
    sent, taken,
    holds,    \* the pieces of memory a program has open or mapped
    shut      \* the socket is closed
vars == <<pc, again, counted, refuses, made, agrees, kind, channel, ring, sent, taken, holds, shut>>
Init ==
    /\ pc = [p \in Programs |-> "start"]
    \* A program that has been started again remembers no failures.
    /\ again \in [Programs -> BOOLEAN] /\ counted \in {c \in [Programs -> BOOLEAN] : \A p \in Programs : again[p] => ~c[p]}
    /\ refuses = [p \in Programs |-> FALSE]
    /\ made = [p \in Programs |-> FALSE] /\ agrees = [p \in Programs |-> FALSE] /\ kind = [p \in Programs |-> "none"]
    /\ channel = [p \in Programs |-> <<>>] /\ ring = [p \in Programs |-> <<>>]
    /\ sent = [p \in Programs |-> 0] /\ taken = [p \in Programs |-> 0]
    /\ holds = [p \in Programs |-> {}] /\ shut = FALSE
Go(p, step) == pc' = [pc EXCEPT ![p] = step]
\* A write to a closed socket goes nowhere.
Put(p, what) == channel' = IF shut THEN channel ELSE [channel EXCEPT ![p] = Append(@, what)]
First(p, what) == channel[Other(p)] # <<>> /\ Head(channel[Other(p)])[1] = what
Read(p, then) == [then EXCEPT ![Other(p)] = Tail(@)]

SayWhichRun(p) ==
    /\ pc[p] = "start" /\ Put(p, <<"run", again[p]>>) /\ Go(p, "told")
    /\ UNCHANGED <<again, counted, refuses, made, agrees, kind, ring, sent, taken, holds, shut>>

Offer(p) ==
    /\ pc[p] = "told" /\ (WaitForRun => First(p, "run"))
    /\ LET refusing == counted[p] /\ (WaitForRun => ~Head(channel[Other(p)])[2])
           left == IF WaitForRun THEN Read(p, channel) ELSE channel IN
        /\ refuses' = [refuses EXCEPT ![p] = refusing]
        /\ \E can \in (IF refusing THEN {FALSE} ELSE BOOLEAN) :
            /\ made' = [made EXCEPT ![p] = can]
            /\ holds' = [holds EXCEPT ![p] = IF can THEN {p} ELSE {}]
            /\ channel' = IF shut THEN left ELSE [left EXCEPT ![p] = Append(@, <<"offer", can>>)]
    /\ Go(p, "offered") /\ UNCHANGED <<again, counted, agrees, kind, ring, sent, taken, shut>>
\* Only without WaitForRun: the other says which run it is when nobody waits for it.
IgnoreRun(p) ==
    /\ ~WaitForRun /\ pc[p] = "offered" /\ First(p, "run") /\ channel' = Read(p, channel)
    /\ UNCHANGED <<pc, again, counted, refuses, made, agrees, kind, ring, sent, taken, holds, shut>>

Settle(p, both) ==
    /\ kind' = [kind EXCEPT ![p] = IF both THEN "memory" ELSE "socket"]
    /\ Go(p, "open")
Kept(p, both, held) == IF both \/ ~LetGo THEN held ELSE {}

\* It may refuse what it is offered: another version, a size or seals that are not the ones expected, or no room to map it.
Answer(p) ==
    /\ pc[p] = "offered" /\ First(p, "offer")
    /\ \E usable \in (IF Head(channel[Other(p)])[2] THEN BOOLEAN ELSE {FALSE}) :
        LET yes == usable /\ made[p]
            held == holds[p] \cup (IF Head(channel[Other(p)])[2] THEN {Other(p)} ELSE {}) IN
        /\ agrees' = [agrees EXCEPT ![p] = yes]
        /\ channel' = Read(p, IF shut THEN channel ELSE [channel EXCEPT ![p] = Append(@, <<"answer", yes>>)])
        /\ IF WaitForAnswer
           THEN Go(p, "answered") /\ UNCHANGED kind /\ holds' = [holds EXCEPT ![p] = Kept(p, yes, held)]
           ELSE Settle(p, yes) /\ holds' = [holds EXCEPT ![p] = Kept(p, yes, held)]
    /\ UNCHANGED <<again, counted, refuses, made, ring, sent, taken, shut>>

ReadAnswer(p) ==
    /\ pc[p] = "answered" /\ First(p, "answer")
    /\ LET both == agrees[p] /\ Head(channel[Other(p)])[2] IN
        /\ Settle(p, both) /\ holds' = [holds EXCEPT ![p] = Kept(p, both, @)]
    /\ channel' = Read(p, channel) /\ UNCHANGED <<again, counted, refuses, made, agrees, ring, sent, taken, shut>>
\* Only without WaitForAnswer: the answer arrives when nobody waits for it.
IgnoreAnswer(p) ==
    /\ pc[p] = "open" /\ First(p, "answer") /\ channel' = Read(p, channel)
    /\ UNCHANGED <<pc, again, counted, refuses, made, agrees, kind, ring, sent, taken, holds, shut>>

Send(p) ==
    /\ pc[p] = "open" /\ ~shut /\ sent[p] < Messages /\ sent' = [sent EXCEPT ![p] = @ + 1]
    /\ IF kind[p] = "memory" THEN ring' = [ring EXCEPT ![p] = Append(@, sent[p] + 1)] /\ UNCHANGED channel
                             ELSE Put(p, <<"message", sent[p] + 1>>) /\ UNCHANGED ring
    /\ UNCHANGED <<pc, again, counted, refuses, made, agrees, kind, taken, holds, shut>>
Take(p) ==
    /\ pc[p] = "open" /\ taken' = [taken EXCEPT ![p] = @ + 1]
    /\ IF kind[p] = "memory" THEN ring[Other(p)] # <<>> /\ ring' = Read(p, ring) /\ UNCHANGED channel
                             ELSE First(p, "message") /\ channel' = Read(p, channel) /\ UNCHANGED ring
    /\ UNCHANGED <<pc, again, counted, refuses, made, agrees, kind, sent, holds, shut>>

\* The connection is over for a program when the socket is closed and it has read all that came first.
NothingLeftToRead(p) == channel[Other(p)] = <<>> /\ (kind[p] = "memory" => ring[Other(p)] = <<>>)
Finish(p) ==
    /\ pc[p] \in {"told", "offered", "answered", "open"} /\ shut /\ (ReadToEnd => NothingLeftToRead(p))
    /\ Go(p, "over") /\ holds' = [holds EXCEPT ![p] = {}]
    /\ UNCHANGED <<again, counted, refuses, made, agrees, kind, channel, ring, sent, taken, shut>>
GiveUp(p) ==
    /\ TimeLimit /\ pc[p] \in {"told", "offered", "answered"} /\ ~shut /\ channel[Other(p)] = <<>>
    /\ shut' = TRUE /\ UNCHANGED <<pc, again, counted, refuses, made, agrees, kind, channel, ring, sent, taken, holds>>
\* The operating system closes everything a dead program had.
Die(p) ==
    /\ pc[p] # "dead" /\ Go(p, "dead") /\ shut' = TRUE /\ holds' = [holds EXCEPT ![p] = {}]
    /\ UNCHANGED <<again, counted, refuses, made, agrees, kind, channel, ring, sent, taken>>
Stop(p) ==
    /\ pc[p] \notin {"dead", "over", "stopped"} /\ Go(p, "stopped")
    /\ UNCHANGED <<again, counted, refuses, made, agrees, kind, channel, ring, sent, taken, holds, shut>>

Work(p) == SayWhichRun(p) \/ Offer(p) \/ IgnoreRun(p) \/ Answer(p) \/ ReadAnswer(p) \/ IgnoreAnswer(p) \/ Send(p) \/ Take(p) \/ Finish(p)
Next == \E p \in Programs : Work(p) \/ GiveUp(p) \/ Die(p) \/ Stop(p)
Spec == Init /\ [][Next]_vars /\ \A p \in Programs : WF_vars(Work(p)) /\ WF_vars(GiveUp(p))

Settled(p) == kind[p] # "none"
BothSettleOnTheSame == (Settled("a") /\ Settled("b")) => kind["a"] = kind["b"]
\* Failures with an earlier run of a program are never held against the run that has been started since.
NoRefusalAfterARestart == \A p \in Programs : refuses[p] => ~again[Other(p)]
\* A program that uses the socket, or whose connection is over, holds no memory.
NoMemoryLeftOver == \A p \in Programs : (pc[p] \in {"over", "dead"} \/ (pc[p] = "open" /\ kind[p] = "socket")) => holds[p] = {}
\* A program that had settled and finds the connection over has taken all that the other sent on it.
NothingSentIsLeftBehind == \A p \in Programs : (pc[p] = "over" /\ Settled(p)) => taken[p] = sent[Other(p)]
\* In the end a program that goes on has settled and taken everything, or its connection is over, or it has settled and the other has stopped,
\* which is a matter for the leases.
MayStay(p) == pc[p] = "open" /\ (taken[p] = Messages \/ pc[Other(p)] = "stopped")
NeverLeftWaiting == \A p \in Programs : <>[](pc[p] \in {"over", "dead", "stopped"} \/ MayStay(p))
=============================================================================
