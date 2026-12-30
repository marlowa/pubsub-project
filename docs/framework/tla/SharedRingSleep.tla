--------------------------- MODULE SharedRingSleep ---------------------------
(***************************************************************************)
(* A specification of how the two ends of the ring in shared memory sleep  *)
(* and wake one another, as docs/framework/shared_memory_between_          *)
(* programs.md describes, written before any code. SharedRing.tla checks   *)
(* how the messages themselves are passed.                                 *)
(*                                                                         *)
(* The reader, finding no message, sets a flag to say it is going to       *)
(* sleep, looks once more, and sleeps only if there is still none. A       *)
(* writer, after completing a message, looks at that flag, and if it is    *)
(* set signals the reader's eventfd. A writer that finds the ring full,    *)
(* and can wait, does the same the other way: it sets a flag of its own,   *)
(* looks once more, and sleeps only if there is still no room. The reader, *)
(* once it has taken a message and the ring is no more than half full,     *)
(* looks at each writer's flag, and signals that writer if it is set.      *)
(*                                                                         *)
(* Each program may only read the memory the other writes, so a flag is    *)
(* cleared by the thread that set it, when it wakes, and never by the one  *)
(* that signals. A signal stays until the sleeper takes it, as with an     *)
(* eventfd, so one sent before the other sleeps is not lost.               *)
(*                                                                         *)
(* A processor may let a thread's read overtake its own earlier write: the *)
(* write waits in the processor's store buffer, where no other thread sees *)
(* it. With InOrder = FALSE each thread has such a buffer, holding its     *)
(* writes in order, and they become visible one at a time at any later     *)
(* moment. A thread's own reads see its own buffered writes. That is what  *)
(* x86 processors do. InOrder = TRUE is what memory_order_seq_cst gives.   *)
(* It says nothing about processors that also reorder writes with writes.  *)
(*                                                                         *)
(* Each of these constants has a configuration in which TLC must find the  *)
(* fault its other value makes:                                            *)
(*   LookAgain = FALSE: a thread sleeps without looking again after        *)
(*     setting its flag.                                                   *)
(*   InOrder = FALSE: a thread looks before its own write can be seen.     *)
(*                                                                         *)
(* Sleeping threads also wake by themselves once a second in the code.     *)
(* That is left out, so that the specification does not depend on it.      *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Writers,    \* the threads that send
    Room,       \* the messages the ring holds
    Messages,   \* the messages each writer sends
    LookAgain, InOrder

Reader == "reader"
Threads == Writers \cup {Reader}

VARIABLES
    done,    \* done[w]: the messages w has completed; done[Reader]: the messages taken. As every thread can see it
    flag,    \* each thread's flag that it is going to sleep, as every thread can see it
    buffer,  \* each thread's writes that only it can see
    signal,  \* each thread's eventfd has been signalled
    held,    \* the room each writer has reserved and not yet completed
    pc,
    tell     \* the writers whose flags the reader has still to look at

vars == <<done, flag, buffer, signal, held, pc, tell>>

RECURSIVE Sum(_, _)
Sum(f, S) == IF S = {} THEN 0 ELSE LET x == CHOOSE y \in S : TRUE IN f[x] + Sum(f, S \ {x})

\* What thread t sees of its own count and flag: its newest buffered write if there is one.
RECURSIVE Last(_, _, _)
Last(b, kind, otherwise) ==
    IF b = <<>> THEN otherwise
    ELSE IF b[Len(b)][1] = kind THEN b[Len(b)][2] ELSE Last(SubSeq(b, 1, Len(b) - 1), kind, otherwise)
Own(t) == Last(buffer[t], "done", done[t])

\* How many messages the reader sees waiting, and how many places writer w sees taken. Reserving room is a compare-and-swap,
\* which every thread sees at once, so the room other writers hold is counted with what they have completed, wherever that is.
Waiting == Sum(done, Writers) - Own(Reader)
Taken == Sum([w \in Writers |-> Own(w) + held[w]], Writers) - done[Reader]
Used == Sum(done, Writers) - Own(Reader)

Write(t, kind, value) ==
    IF InOrder
    THEN /\ UNCHANGED buffer
         /\ IF kind = "done" THEN done' = [done EXCEPT ![t] = value] /\ UNCHANGED flag
                             ELSE flag' = [flag EXCEPT ![t] = value] /\ UNCHANGED done
    ELSE /\ buffer' = [buffer EXCEPT ![t] = Append(@, <<kind, value>>)]
         /\ UNCHANGED <<done, flag>>

BecomeVisible(t) ==
    /\ buffer[t] # <<>>
    /\ LET first == Head(buffer[t]) IN
       IF first[1] = "done" THEN done' = [done EXCEPT ![t] = first[2]] /\ UNCHANGED flag
                            ELSE flag' = [flag EXCEPT ![t] = first[2]] /\ UNCHANGED done
    /\ buffer' = [buffer EXCEPT ![t] = Tail(@)]
    /\ UNCHANGED <<signal, held, pc, tell>>

Init ==
    /\ done = [t \in Threads |-> 0]
    /\ flag = [t \in Threads |-> FALSE]
    /\ buffer = [t \in Threads |-> <<>>]
    /\ signal = [t \in Threads |-> FALSE]
    /\ held = [w \in Writers |-> 0]
    /\ pc = [t \in Threads |-> "look"]
    /\ tell = {}

Go(t, step) == pc' = [pc EXCEPT ![t] = step]

(***************************************************************************)
(* A writer.                                                               *)
(***************************************************************************)
WriterLook(w) ==
    /\ pc[w] = "look" /\ Own(w) < Messages
    /\ IF Taken < Room THEN held' = [held EXCEPT ![w] = 1] /\ Go(w, "complete")
                       ELSE UNCHANGED held /\ Go(w, "set_flag")
    /\ UNCHANGED <<done, flag, buffer, signal, tell>>

Complete(w) ==
    /\ pc[w] = "complete"
    /\ Write(w, "done", Own(w) + 1)
    /\ held' = [held EXCEPT ![w] = 0]
    /\ Go(w, "see_flag")
    /\ UNCHANGED <<signal, tell>>

SeeReadersFlag(w) ==
    /\ pc[w] = "see_flag"
    /\ signal' = IF flag[Reader] THEN [signal EXCEPT ![Reader] = TRUE] ELSE signal
    /\ Go(w, "look")
    /\ UNCHANGED <<done, flag, buffer, held, tell>>

WriterLookAgain(w) ==
    /\ pc[w] = "look_again"
    /\ Go(w, IF Taken < Room THEN "clear_flag" ELSE "asleep")
    /\ UNCHANGED <<done, flag, buffer, signal, held, tell>>

(***************************************************************************)
(* The reader.                                                             *)
(***************************************************************************)
ReaderLook ==
    /\ pc[Reader] = "look"
    /\ Go(Reader, IF Waiting > 0 THEN "take" ELSE "set_flag")
    /\ UNCHANGED <<done, flag, buffer, signal, held, tell>>

Take ==
    /\ pc[Reader] = "take"
    /\ Write(Reader, "done", Own(Reader) + 1)
    /\ Go(Reader, "see_used")
    /\ UNCHANGED <<signal, held, tell>>

SeeUsed ==
    /\ pc[Reader] = "see_used"
    /\ tell' = IF 2 * Used <= Room THEN Writers ELSE {}
    /\ Go(Reader, "see_flags")
    /\ UNCHANGED <<done, flag, buffer, signal, held>>

SeeWritersFlags ==
    /\ pc[Reader] = "see_flags"
    /\ IF tell = {}
       THEN Go(Reader, "look") /\ UNCHANGED <<tell, signal>>
       ELSE \E w \in tell :
                /\ tell' = tell \ {w}
                /\ signal' = IF flag[w] THEN [signal EXCEPT ![w] = TRUE] ELSE signal
                /\ UNCHANGED pc
    /\ UNCHANGED <<done, flag, buffer, held>>

ReaderLookAgain ==
    /\ pc[Reader] = "look_again"
    /\ Go(Reader, IF Waiting > 0 THEN "clear_flag" ELSE "asleep")
    /\ UNCHANGED <<done, flag, buffer, signal, held, tell>>

(***************************************************************************)
(* What both do to sleep and wake.                                         *)
(***************************************************************************)
SetFlag(t) ==
    /\ pc[t] = "set_flag"
    /\ Write(t, "flag", TRUE)
    /\ Go(t, IF LookAgain THEN "look_again" ELSE "asleep")
    /\ UNCHANGED <<signal, held, tell>>

Wake(t) ==
    /\ pc[t] = "asleep" /\ signal[t]
    /\ signal' = [signal EXCEPT ![t] = FALSE]
    /\ Go(t, "clear_flag")
    /\ UNCHANGED <<done, flag, buffer, held, tell>>

ClearFlag(t) ==
    /\ pc[t] = "clear_flag"
    /\ Write(t, "flag", FALSE)
    /\ Go(t, "look")
    /\ UNCHANGED <<signal, held, tell>>

Step(t) ==
    \/ SetFlag(t) \/ Wake(t) \/ ClearFlag(t)
    \/ t = Reader /\ (ReaderLook \/ Take \/ SeeUsed \/ SeeWritersFlags \/ ReaderLookAgain)
    \/ t \in Writers /\ (WriterLook(t) \/ Complete(t) \/ SeeReadersFlag(t) \/ WriterLookAgain(t))

Next == \E t \in Threads : Step(t) \/ BecomeVisible(t)

\* Every thread that can go on does, and every write is seen in the end.
Spec == Init /\ [][Next]_vars /\ \A t \in Threads : WF_vars(Step(t)) /\ WF_vars(BecomeVisible(t))

(***************************************************************************)
(* What must hold.                                                         *)
(***************************************************************************)
TypeOK ==
    /\ done \in [Threads -> 0..(Cardinality(Writers) * Messages)]
    /\ flag \in [Threads -> BOOLEAN]
    /\ signal \in [Threads -> BOOLEAN]
    /\ \A t \in Threads : Len(buffer[t]) <= 8
    /\ tell \subseteq Writers

NeverTooMany == Taken <= Room /\ Waiting >= 0

Settled(t) == pc[t] = "asleep" /\ ~signal[t] /\ buffer[t] = <<>>

\* The reader is never asleep, with no signal, while a message waits, unless a writer is just about to look at its flag.
ReaderNeverForgotten ==
    ~(/\ Settled(Reader) /\ Sum(done, Writers) > done[Reader]
      /\ \A w \in Writers : pc[w] # "see_flag" /\ buffer[w] = <<>>)

\* No writer is asleep, with no signal, while the reader is asleep too, unless another writer is about to wake the reader: one that
\* has reserved room and not yet completed its message, or has completed it and not yet looked at the reader's flag.
WriterNeverForgotten ==
    ~(/\ Settled(Reader) /\ \E w \in Writers : Settled(w)
      /\ \A w \in Writers : held[w] = 0 /\ pc[w] # "see_flag" /\ buffer[w] = <<>>)

\* Every message sent is taken in the end.
EveryMessageTaken == <>(done[Reader] = Cardinality(Writers) * Messages)

=============================================================================
