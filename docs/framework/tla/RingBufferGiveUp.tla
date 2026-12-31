--------------------------- MODULE RingBufferGiveUp ---------------------------
(***************************************************************************)
(* When two programs stop using shared memory because it keeps failing.    *)
(*                                                                         *)
(* A failure is damage, or a message never completed, found while both     *)
(* programs run. The program that finds it says so on the socket, and      *)
(* closes the connection. Either program may find it, or both at once.     *)
(* Each program counts the connections that failed. When it has counted    *)
(* Limit of them it offers no memory, so the next connection uses the      *)
(* socket. The count is of failures with one run of the other program, and *)
(* begins again when either is started again.                              *)
(*                                                                         *)
(* A connection may also close for a reason that is not counted. The time  *)
(* within which the failures must come is left out: the model has them all *)
(* come within it.                                                         *)
(*                                                                         *)
(* Each of these constants has a configuration in which TLC must find the  *)
(* fault its other value makes:                                            *)
(*   TellOther = FALSE: only the program that finds a failure counts it.   *)
(*   OncePerConnection = FALSE: a program that finds a failure and is told *)
(*     of one, on the same connection, counts two.                         *)
(*   LearnFirst = FALSE: a program connects again before it has read the   *)
(*     old socket to its end.                                              *)
(*   ForgetAtRestart = FALSE: a program goes on with its count when the    *)
(*     other has been started again.                                       *)
(***************************************************************************)
EXTENDS Naturals
CONSTANTS Limit, Lives, TellOther, OncePerConnection, LearnFirst, ForgetAtRestart
Programs == {"a", "b"}
Other(p) == IF p = "a" THEN "b" ELSE "a"
VARIABLES
    life,       \* which run of each program this is
    count,      \* the failures each has counted
    countedFor, \* the run of the other program that the count is for
    uses,       \* what the connection uses: "nothing", "memory" or "socket"
    foundBy,    \* the programs that found a failure on this connection
    finished,   \* the programs that have read this connection to its end
    closed,
    failures    \* connections that failed since either program was last started
vars == <<life, count, countedFor, uses, foundBy, finished, closed, failures>>
Init ==
    /\ life = [p \in Programs |-> 1] /\ count = [p \in Programs |-> 0] /\ countedFor = [p \in Programs |-> 0]
    /\ uses = "nothing" /\ foundBy = {} /\ finished = Programs /\ closed = TRUE /\ failures = 0

CountAtOffer(p) == IF ForgetAtRestart /\ countedFor[p] # life[Other(p)] THEN 0 ELSE count[p]
Connect ==
    /\ closed /\ (LearnFirst => finished = Programs)
    /\ count' = [p \in Programs |-> CountAtOffer(p)] /\ countedFor' = [p \in Programs |-> life[Other(p)]]
    /\ uses' = IF \A p \in Programs : CountAtOffer(p) < Limit THEN "memory" ELSE "socket"
    /\ closed' = FALSE /\ foundBy' = {} /\ finished' = {} /\ UNCHANGED <<life, failures>>
\* The second program can find a failure too, until it has read that the first did.
Find(p) ==
    /\ uses = "memory" /\ p \notin finished /\ p \notin foundBy /\ (closed => foundBy # {})
    /\ foundBy' = foundBy \cup {p} /\ closed' = TRUE
    /\ count' = [count EXCEPT ![p] = @ + 1]
    /\ failures' = IF foundBy = {} THEN failures + 1 ELSE failures
    /\ UNCHANGED <<life, countedFor, uses, finished>>
CloseForAnotherReason == ~closed /\ closed' = TRUE /\ UNCHANGED <<life, count, countedFor, uses, foundBy, finished, failures>>
ReadToTheEnd(p) ==
    /\ closed /\ p \notin finished /\ finished' = finished \cup {p}
    /\ count' = IF TellOther /\ Other(p) \in foundBy /\ (p \notin foundBy \/ ~OncePerConnection) THEN [count EXCEPT ![p] = @ + 1] ELSE count
    /\ UNCHANGED <<life, countedFor, uses, foundBy, closed, failures>>
StartAgain(p) ==
    /\ life[p] < Lives /\ life' = [life EXCEPT ![p] = @ + 1]
    /\ count' = [count EXCEPT ![p] = 0] /\ countedFor' = [countedFor EXCEPT ![p] = 0]
    /\ finished' = finished \cup {p} /\ closed' = TRUE /\ failures' = 0 /\ UNCHANGED <<uses, foundBy>>
Next == Connect \/ CloseForAnotherReason \/ \E p \in Programs : Find(p) \/ ReadToTheEnd(p) \/ StartAgain(p)
Spec == Init /\ [][Next]_vars

NeverFailsMoreThanTheLimit == failures <= Limit
OnlyGivesUpAtTheLimit == (uses = "socket" /\ ~closed) => failures = Limit
=============================================================================
