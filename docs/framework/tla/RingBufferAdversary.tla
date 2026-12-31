------------------------- MODULE RingBufferAdversary -------------------------
(***************************************************************************)
(* The ring buffer and the sleeping and waking of its two ends in one      *)
(* specification, with everything that can go wrong allowed at any step. A *)
(* message takes one slot. The adversary may:                              *)
(*   - hold any thread up for ever between any two steps;                  *)
(*   - hand the writing over from one thread to another between any two     *)
(*     messages;                                                           *)
(*   - delay the moment a write is seen by other threads;                  *)
(*   - wake any thread for no reason;                                      *)
(*   - kill either program, or have a writer that may not wait close the   *)
(*     connection because the ring buffer is full.                         *)
(* One thread at a time writes: the owner. A writer in Waiters sleeps when *)
(* the ring buffer is full. The others close the connection.               *)
(*                                                                         *)
(* With Damages = 1 it may also overwrite one value in the memory with any *)
(* other, at any step: a mark, the position in a header, the content of a  *)
(* message, the published reserved position, the reader's position, or the *)
(* flag of any thread.                                                     *)
(* Then a thread that sleeps wakes by itself now and then, and the reader  *)
(* closes the connection if a reserved message stays incomplete. With      *)
(* WriterStops a writer stops for ever at any step instead.                *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets
CONSTANTS Writers, Waiters, Slots, Messages,
    OneAtATime,      \* TRUE: a thread writes only while it is the owner
    HandOvers,       \* how often the writing is handed over by a thread that has more to send
    InOrder,         \* TRUE: a write is seen before the thread's next read (memory_order_seq_cst)
    MarkAfterMessage,\* TRUE: a mark is never seen before the message it marks (a release store)
    LookAgain, Spurious,
    Damages,         \* how many times a value is overwritten, or a writer stops
    WriterStops,     \* TRUE: a writer stops for ever, and its program goes on, instead of a value being overwritten
    CheckHeader, CheckContent, CheckAfterCopy, CheckOwnPosition, TimeLimit, WakeByItself \* the rules that answer for damage
Reader == "reader"
Threads == Writers \cup {Reader}
Empty == <<"empty", 0, 99>>   \* 99: no position, because memory never written to has no right check value
Damaged == 0          \* the content of a message that has been overwritten: no message has this number
Total == Cardinality(Writers) * Messages
VARIABLES owner, handed, published, left, last,
    reserved, slot, mark, readTo, flag, buffer, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due
vars == <<owner, handed, published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>
Go(t, step) == pc' = [pc EXCEPT ![t] = step]
Idx(p) == p % Slots

Init ==
    /\ owner \in Writers /\ handed = 0 /\ published = 0 /\ left = Damages /\ last = 0
    /\ reserved = 0 /\ readTo = 0 /\ next = 0 /\ got = Empty
    /\ slot = [i \in 0..(Slots-1) |-> Empty] /\ mark = [i \in 0..(Slots-1) |-> 0]
    /\ flag = [t \in Threads |-> FALSE] /\ buffer = [t \in Threads |-> <<>>] /\ signal = [t \in Threads |-> FALSE]
    /\ pc = [t \in Threads |-> "queue"] /\ sent = [w \in Writers |-> 0] /\ pos = [w \in Writers |-> 0] /\ saw = [w \in Writers |-> 0]
    /\ received = <<>> /\ tell = {} /\ died = "none" /\ told = [t \in Threads |-> FALSE] /\ order = <<>> /\ due = 0

\* A write: <<what, where, value>>.
Put(t, writes) == buffer' = [buffer EXCEPT ![t] = @ \o writes]
Apply(e) ==
    /\ slot' = IF e[1] = "slot" THEN [slot EXCEPT ![e[2]] = e[3]] ELSE slot
    /\ mark' = IF e[1] = "mark" THEN [mark EXCEPT ![e[2]] = e[3]] ELSE mark
    /\ readTo' = IF e[1] = "readTo" THEN e[3] ELSE readTo
    /\ flag' = IF e[1] = "flag" THEN [flag EXCEPT ![e[2]] = e[3]] ELSE flag
Without(b, i) == SubSeq(b, 1, i - 1) \o SubSeq(b, i + 1, Len(b))
\* The oldest write is seen first; without MarkAfterMessage, a mark may be seen before the message in front of it.
Seen(t) ==
    /\ buffer[t] # <<>>
    /\ \E i \in 1..Len(buffer[t]) :
        /\ i = 1 \/ (~MarkAfterMessage /\ i = 2 /\ buffer[t][2][1] = "mark")
        /\ Apply(buffer[t][i])
        /\ buffer' = [buffer EXCEPT ![t] = Without(@, i)]
    /\ UNCHANGED <<published, left, last, reserved, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>
\* A read of what the other program writes: with InOrder, only once the thread's own writes have been seen.
MayRead(t) == InOrder => buffer[t] = <<>>

RECURSIVE CompleteFrom(_)
CompleteFrom(i) == IF i > Len(order) \/ mark[Idx(i-1)] # i THEN i - 1 ELSE CompleteFrom(i + 1)
CompleteNow == LET read == Len(received) IN IF CompleteFrom(read + 1) > read THEN CompleteFrom(read + 1) ELSE read

End(who, dead) ==
    /\ died' = who
    /\ due' = CompleteNow
    /\ signal' = [t \in Threads |-> signal[t] \/ t \notin dead]
Alive(t) == ~(died = "writers" /\ t \in Writers) /\ ~(died = "reader" /\ t = Reader)
Die(who, dead) ==
    /\ died = "none" /\ \A t \in dead : buffer[t] = <<>>
    /\ End(who, dead)
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, pc, sent, pos, saw, next, got, received, tell, told, order>>
WakeForNothing(t) ==
    /\ Spurious /\ ~signal[t] /\ pc[t] = "asleep"
    /\ signal' = [signal EXCEPT ![t] = TRUE]
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>

LookAtQueue(t) ==
    /\ pc[t] = "queue"
    /\ (OneAtATime /\ t \in Writers) => (owner = t \/ died # "none" \/ sent[t] = Messages)
    /\ told' = [told EXCEPT ![t] = died # "none"]
    /\ Go(t, IF t \in Writers /\ (died # "none" \/ sent[t] = Messages) THEN "stopped" ELSE "look")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, order, due>>

\* ---- A writer
WLook(w) ==
    /\ pc[w] = "look" /\ MayRead(w)
    /\ saw' = [saw EXCEPT ![w] = readTo]
    /\ Go(w, "room")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, next, got, received, tell, died, told, order, due>>
Close(who, w) == buffer[w] = <<>> /\ (IF died = "none" THEN End(who, {}) ELSE UNCHANGED <<died, due, signal>>)
WRoom(w) == \* saw: the reader's position read before; pos: the reserved position read now
    /\ pc[w] = "room" /\ MayRead(w)
    /\ IF saw[w] < last \/ saw[w] > reserved
       THEN Go(w, "queue") /\ Close("damage", w) /\ UNCHANGED <<last, pos>>
       ELSE /\ last' = saw[w]
            /\ IF reserved < saw[w] + Slots THEN Go(w, "reserve") /\ pos' = [pos EXCEPT ![w] = reserved] /\ UNCHANGED <<died, due, signal>>
               ELSE IF w \in Waiters THEN Go(w, "set_flag") /\ UNCHANGED <<died, due, signal, pos>>
               ELSE Go(w, "queue") /\ Close("closed", w) /\ UNCHANGED pos
    /\ UNCHANGED <<published, left, reserved, slot, mark, readTo, flag, buffer, sent, saw, next, got, received, tell, told, order>>
WReserve(w) == \* in the sending program's own memory
    /\ pc[w] = "reserve" /\ Go(w, "publish")
    /\ reserved' = pos[w] + 1 /\ order' = Append(order, <<w, sent[w] + 1, pos[w]>>)
    /\ UNCHANGED <<published, left, last, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, due>>
WPublish(w) ==
    /\ pc[w] = "publish" /\ MayRead(w) /\ Go(w, "write")
    /\ published' = pos[w] + 1
    /\ UNCHANGED <<left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>
WWrite(w) ==
    /\ pc[w] = "write"
    /\ Put(w, <<<<"slot", Idx(pos[w]), <<w, sent[w] + 1, pos[w]>>>>, <<"mark", Idx(pos[w]), pos[w] + 1>>>>)
    /\ sent' = [sent EXCEPT ![w] = @ + 1]
    /\ Go(w, "see_flag")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, signal, pos, saw, next, got, received, tell, died, told, order, due>>
WSeeFlag(w) ==
    /\ pc[w] = "see_flag" /\ MayRead(w)
    /\ signal' = IF flag[Reader] THEN [signal EXCEPT ![Reader] = TRUE] ELSE signal
    /\ Go(w, "queue")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, died, told, order, due>>
WLookAgain(w) ==
    /\ pc[w] = "look_again" /\ MayRead(w)
    /\ Go(w, IF reserved < readTo + Slots THEN "clear_flag" ELSE "asleep")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>

\* ---- The reader
RLook ==
    /\ pc[Reader] = "look" /\ MayRead(Reader)
    /\ IF mark[Idx(next)] = next + 1 THEN Go(Reader, "copy") /\ UNCHANGED <<died, due, signal>>
       ELSE IF mark[Idx(next)] > next + 1 \/ (CheckOwnPosition /\ readTo # next) THEN Go(Reader, "refuse") /\ UNCHANGED <<died, due, signal>>
       ELSE Go(Reader, IF told[Reader] THEN "stopped" ELSE "set_flag") /\ UNCHANGED <<died, due, signal>>
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, told, order>>
\* The header and the content are one step here. RingBufferDamage.tla has them apart.
RCopy ==
    /\ pc[Reader] = "copy" /\ got' = slot[Idx(next)]
    /\ Go(Reader, IF (CheckHeader /\ slot[Idx(next)][3] # next) \/ (CheckContent /\ slot[Idx(next)][2] = Damaged) THEN "refuse" ELSE "after_copy")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, received, tell, died, told, order, due>>
RAfterCopy ==
    /\ pc[Reader] = "after_copy" /\ Go(Reader, IF CheckAfterCopy /\ published > next + Slots THEN "refuse" ELSE "tell")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>
\* Once damage has been found nothing more is taken.
RRefuse ==
    /\ pc[Reader] = "refuse" /\ Go(Reader, "stopped") /\ Close("damage", Reader)
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, told, order>>
RTell ==
    /\ pc[Reader] = "tell"
    /\ received' = Append(received, got) /\ next' = next + 1 /\ got' = Empty
    /\ Put(Reader, <<<<"readTo", 0, next + 1>>>>)
    /\ Go(Reader, "see_used")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, signal, sent, pos, saw, tell, died, told, order, due>>
\* The limit is far longer than a thread is held up for, so it passes only when no writer is part of the way through a message.
RTimeLimit ==
    /\ TimeLimit /\ left < Damages /\ died = "none" /\ pc[Reader] = "asleep" /\ published # next /\ mark[Idx(next)] # next + 1
    /\ \A w \in Writers : pc[w] \notin {"publish", "write"} /\ \A i \in 1..Len(buffer[w]) : buffer[w][i][1] = "flag"
    /\ Close("damage", Reader)
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, pc, sent, pos, saw, next, got, received, tell, told, order>>
RSeeUsed ==
    /\ pc[Reader] = "see_used" /\ MayRead(Reader)
    /\ tell' = IF 2 * published <= Slots + 2 * next THEN Waiters ELSE {}
    /\ Go(Reader, "see_flags")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, died, told, order, due>>
RSeeFlags ==
    /\ pc[Reader] = "see_flags"
    /\ IF tell = {} THEN Go(Reader, "queue") /\ UNCHANGED <<tell, signal>>
       ELSE \E w \in tell : tell' = tell \ {w} /\ signal' = (IF flag[w] THEN [signal EXCEPT ![w] = TRUE] ELSE signal) /\ UNCHANGED pc
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, died, told, order, due>>
RLookAgain ==
    /\ pc[Reader] = "look_again" /\ MayRead(Reader)
    /\ Go(Reader, IF mark[Idx(next)] = next + 1 THEN "clear_flag" ELSE "asleep")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>

\* ---- Both
SetFlag(t) ==
    /\ pc[t] = "set_flag" /\ Put(t, <<<<"flag", t, TRUE>>>>) /\ Go(t, IF LookAgain THEN "look_again" ELSE "asleep")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>
Wake(t) ==
    /\ pc[t] = "asleep" /\ signal[t] /\ signal' = [signal EXCEPT ![t] = FALSE] /\ Go(t, "clear_flag")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, died, told, order, due>>
ClearFlag(t) ==
    /\ pc[t] = "clear_flag" /\ Put(t, <<<<"flag", t, FALSE>>>>) /\ Go(t, "queue")
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>

\* A thread that sleeps wakes by itself now and then. Left out until there has been damage, so that what the flags do is seen.
WakesByItself(t) ==
    /\ WakeByItself /\ left < Damages /\ Alive(t) /\ pc[t] = "asleep" /\ ~signal[t] /\ signal' = [signal EXCEPT ![t] = TRUE]
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>
\* A writer that has stopped for ever. What it wrote before that is still seen.
Stop(w) ==
    /\ WriterStops /\ left > 0 /\ died = "none" /\ left' = left - 1 /\ pc[w] \notin {"stopped", "stuck"} /\ Go(w, "stuck")
    /\ UNCHANGED <<published, last, reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>
Damage ==
    /\ ~WriterStops /\ left > 0 /\ died = "none" /\ left' = left - 1
    /\ \/ \E i \in 0..(Slots-1), v \in 0..(Total+1) : mark[i] # v /\ mark' = [mark EXCEPT ![i] = v] /\ UNCHANGED <<slot, published, readTo, flag>>
       \/ \E i \in 0..(Slots-1), v \in 0..Total : slot[i][3] # v /\ slot' = [slot EXCEPT ![i][3] = v] /\ UNCHANGED <<mark, published, readTo, flag>>
       \/ \E i \in 0..(Slots-1) : slot' = [slot EXCEPT ![i][2] = Damaged] /\ UNCHANGED <<mark, published, readTo, flag>>
       \/ \E v \in 0..(Total+1) : published # v /\ published' = v /\ UNCHANGED <<slot, mark, readTo, flag>>
       \/ \E v \in 0..(Total+1) : readTo # v /\ readTo' = v /\ UNCHANGED <<slot, mark, published, flag>>
       \/ \E t \in Threads : flag' = [flag EXCEPT ![t] = ~@] /\ UNCHANGED <<slot, mark, published, readTo>>
    /\ UNCHANGED <<last, reserved, buffer, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>

\* The writing passes to another thread, by a message on its queue, which makes what the first has written seen. Not more than so
\* many times, because otherwise two threads could hand it to and fro for ever and send nothing.
HandOver(w) ==
    /\ owner = w /\ died = "none" /\ buffer[w] = <<>>
    /\ \/ pc[w] = "queue" /\ sent[w] < Messages /\ handed < HandOvers /\ handed' = handed + 1
       \/ pc[w] = "stopped" /\ UNCHANGED handed
    /\ \E other \in Writers : sent[other] < Messages /\ other # w /\ owner' = other
    /\ UNCHANGED <<published, left, last, reserved, slot, mark, readTo, flag, buffer, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>
OtherThanHandOver == UNCHANGED <<owner, handed>>

Step(t) ==
    /\ Alive(t)
    /\ \/ LookAtQueue(t) \/ SetFlag(t) \/ Wake(t) \/ ClearFlag(t)
       \/ t \in Writers /\ (WLook(t) \/ WRoom(t) \/ WReserve(t) \/ WPublish(t) \/ WWrite(t) \/ WSeeFlag(t) \/ WLookAgain(t))
       \/ t = Reader /\ (RLook \/ RCopy \/ RAfterCopy \/ RRefuse \/ RTell \/ RSeeUsed \/ RSeeFlags \/ RLookAgain)
Next == \/ \E w \in Writers : HandOver(w)
        \/ /\ OtherThanHandOver
           /\ \/ \E t \in Threads : Step(t) \/ Seen(t) \/ WakeForNothing(t) \/ WakesByItself(t)
              \/ RTimeLimit \/ Damage \/ \E w \in Writers : Stop(w)
              \/ Die("reader", {Reader}) \/ Die("writers", Writers)
Spec == Init /\ [][Next]_vars /\ \A t \in Threads : WF_vars(Step(t) /\ OtherThanHandOver) /\ WF_vars(Seen(t) /\ OtherThanHandOver)
                                                      /\ WF_vars(WakesByItself(t) /\ OtherThanHandOver)
             /\ \A w \in Writers : WF_vars(HandOver(w) /\ pc[w] = "stopped")
             /\ SF_vars(RTimeLimit /\ OtherThanHandOver) \* strong, because the time passes though the reader wakes now and then

InOrderAndWhole == Len(received) <= Len(order) /\ \A i \in 1..Len(received) : received[i] = order[i]
NothingCompleteLeftBehind == (pc[Reader] = "stopped" /\ left = Damages) => Len(received) >= due
Quiet(t) == buffer[t] = <<>> /\ pc[t] # "see_flag"
ReaderNeverForgotten ==
    ~(left = Damages /\ died = "none" /\ pc[Reader] = "asleep" /\ ~signal[Reader] /\ buffer[Reader] = <<>> /\ mark[Idx(next)] = next + 1 /\ \A w \in Writers : Quiet(w))
WriterNeverForgotten ==
    ~(/\ left = Damages /\ died = "none" /\ \E w \in Waiters : pc[w] = "asleep" /\ ~signal[w] /\ buffer[w] = <<>>
      /\ pc[Reader] = "asleep" /\ ~signal[Reader] /\ buffer[Reader] = <<>> /\ reserved = next)
\* A connection is closed for damage only when there has been damage.
NeverClosedForNothing == left = Damages => died # "damage"
\* The other writers have done all they had to or wait for a turn that will not come, and nothing published waits.
NothingHeldUp == /\ \E w \in Writers : pc[w] = "stuck"
                 /\ \A w \in Writers : pc[w] \in {"stopped", "stuck"} \/ (owner # w /\ pc[owner] = "stuck")
                 /\ published = next
EveryMessageTaken == <>(died # "none" \/ Len(received) = Total \/ NothingHeldUp)
EndIsNoticed == (died # "none") ~> \A t \in Threads : ~Alive(t) \/ pc[t] \in {"stopped", "stuck"}
=============================================================================
