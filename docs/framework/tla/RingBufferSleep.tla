--------------------------- MODULE RingBufferSleep ---------------------------
(***************************************************************************)
(* A specification of how the two ends of the ring buffer in shared memory *)
(* sleep and wake one another, as                                          *)
(* docs/framework/shared_memory_between_programs.md describes, written     *)
(* before any code. RingBuffer.tla checks how the messages themselves are  *)
(* passed.                                                                 *)
(*                                                                         *)
(* The reader, finding no message, sets a flag to say it is going to       *)
(* sleep, looks once more, and sleeps only if there is still none. A       *)
(* writer, after completing a message, looks at that flag, and if it is    *)
(* set signals the reader's eventfd. A writer that finds the ring buffer   *)
(* full, and can wait, does the same the other way: it sets a flag of its  *)
(* own, looks once more, and sleeps only if there is still no room. The    *)
(* reader, once it has taken a message and the ring buffer is no more than *)
(* half full, looks at each writer's flag, and signals that writer if it   *)
(* is set.                                                                 *)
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
(* Either program may die at any step, which stops its threads at once.    *)
(* The other program's reactor thread then learns that the socket has      *)
(* closed, puts that on the queue of each thread that uses the ring        *)
(* buffer, and signals the same eventfd. A thread looks at its queue       *)
(* before it looks at the ring buffer. The reader, once told, stops when   *)
(* it finds no message; a writer, once told, stops.                        *)
(*                                                                         *)
(* Each of these constants has a configuration in which TLC must find the  *)
(* fault its other value makes:                                            *)
(*   LookAgain = FALSE: a thread sleeps without looking again after        *)
(*     setting its flag.                                                   *)
(*   InOrder = FALSE: a thread looks before its own write can be seen.     *)
(*   CloseSignals = FALSE: the close is put on a thread's queue without    *)
(*     signalling it.                                                      *)
(*                                                                         *)
(* Sleeping threads also wake by themselves once a second in the code.     *)
(* That is left out, so that the specification does not depend on it.      *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets

CONSTANTS
    Writers,    \* the threads that send
    Room,       \* the messages the ring buffer holds
    Messages,   \* the messages each writer sends
    LookAgain, InOrder, CloseSignals

Reader == "reader"
Threads == Writers \cup {Reader}

VARIABLES
    done,    \* done[w]: the messages w has completed; done[Reader]: the messages taken. As every thread can see it
    flag,    \* each thread's flag that it is going to sleep, as every thread can see it
    buffer,  \* each thread's writes that only it can see
    signal,  \* each thread's eventfd has been signalled
    held,    \* the room each writer has reserved and not yet completed
    pc,
    tell,    \* the writers whose flags the reader has still to look at
    died,    \* which program has died: "none", "writers" or "reader"
    told     \* each thread has taken from its queue that the connection is closed

vars == <<done, flag, buffer, signal, held, pc, tell, died, told>>
lifeVars == <<died, told>>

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
    /\ pc = [t \in Threads |-> "queue"]
    /\ tell = {}
    /\ died = "none"
    /\ told = [t \in Threads |-> FALSE]

Go(t, step) == pc' = [pc EXCEPT ![t] = step]

\* A thread of the program that has died takes no step.
Alive(t) == ~(died = "reader" /\ t = Reader) /\ ~(died = "writers" /\ t \in Writers)

\* What a dying program had written is seen before its socket is seen to close.
Die(who) ==
    /\ died = "none"
    /\ LET dead == IF who = "reader" THEN {Reader} ELSE Writers IN
       /\ \A t \in dead : buffer[t] = <<>>
       /\ signal' = [t \in Threads |-> signal[t] \/ (CloseSignals /\ t \notin dead)]
    /\ died' = who
    /\ UNCHANGED <<done, flag, buffer, held, pc, tell, told>>

LookAtQueue(t) ==
    /\ pc[t] = "queue"
    /\ told' = [told EXCEPT ![t] = died # "none"]
    /\ Go(t, IF t \in Writers /\ died # "none" THEN "stopped" ELSE "look")
    /\ UNCHANGED <<done, flag, buffer, signal, held, tell, died>>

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
    /\ Go(w, "queue")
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
    /\ Go(Reader, IF Waiting > 0 THEN "take" ELSE IF told[Reader] THEN "stopped" ELSE "set_flag")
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
       THEN Go(Reader, "queue") /\ UNCHANGED <<tell, signal>>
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
    /\ Go(t, "queue")
    /\ UNCHANGED <<signal, held, tell>>

Work(t) ==
    \/ SetFlag(t) \/ Wake(t) \/ ClearFlag(t)
    \/ t = Reader /\ (ReaderLook \/ Take \/ SeeUsed \/ SeeWritersFlags \/ ReaderLookAgain)
    \/ t \in Writers /\ (WriterLook(t) \/ Complete(t) \/ SeeReadersFlag(t) \/ WriterLookAgain(t))

Step(t) == Alive(t) /\ ((Work(t) /\ UNCHANGED lifeVars) \/ LookAtQueue(t))
Seen(t) == BecomeVisible(t) /\ UNCHANGED lifeVars

Next == (\E t \in Threads : Step(t) \/ Seen(t)) \/ Die("reader") \/ Die("writers")

\* Every thread that can go on does, and every write is seen in the end. Nothing makes a program die.
Spec == Init /\ [][Next]_vars /\ \A t \in Threads : WF_vars(Step(t)) /\ WF_vars(Seen(t))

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

\* The properties about sleeping are for while both programs live. What follows a death is checked further down.
Settled(t) == died = "none" /\ pc[t] = "asleep" /\ ~signal[t] /\ buffer[t] = <<>>

\* The reader is never asleep, with no signal, while a message waits, unless a writer is just about to look at its flag.
ReaderNeverForgotten ==
    ~(/\ Settled(Reader) /\ Sum(done, Writers) > done[Reader]
      /\ \A w \in Writers : pc[w] # "see_flag" /\ buffer[w] = <<>>)

\* No writer is asleep, with no signal, while the reader is asleep too, unless another writer is about to wake the reader: one that
\* has reserved room and not yet completed its message, or has completed it and not yet looked at the reader's flag.
WriterNeverForgotten ==
    ~(/\ Settled(Reader) /\ \E w \in Writers : Settled(w)
      /\ \A w \in Writers : held[w] = 0 /\ pc[w] # "see_flag" /\ buffer[w] = <<>>)

\* A reader that has stopped has taken every message completed.
NothingLeftBehind == pc[Reader] = "stopped" => Own(Reader) = Sum(done, Writers)

\* Every message sent is taken in the end, unless a program dies.
EveryMessageTaken == <>(died # "none" \/ done[Reader] = Cardinality(Writers) * Messages)

\* When one program dies, every thread of the other that uses the ring buffer stops in the end, asleep or not. A writer with nothing more
\* to send, waiting at its queue or its next message, is counted as stopped.
Finished(t) == pc[t] = "stopped" \/ (t \in Writers /\ pc[t] = "look" /\ Own(t) = Messages)
DeathIsNoticed ==
    /\ (died = "writers") ~> Finished(Reader)
    /\ (died = "reader") ~> \A w \in Writers : Finished(w)

=============================================================================
