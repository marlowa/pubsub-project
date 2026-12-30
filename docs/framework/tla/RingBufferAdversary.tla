------------------------- MODULE RingBufferAdversary -------------------------
(***************************************************************************)
(* The ring buffer and the sleeping and waking of its two ends in one      *)
(* specification, with everything that can go wrong allowed at any step. A *)
(* message takes one slot. The adversary may:                              *)
(*   - hold any thread up for ever between any two steps;                  *)
(*   - complete messages in another order than their room was reserved;    *)
(*   - delay the moment a write is seen by other threads;                  *)
(*   - wake any thread for no reason;                                      *)
(*   - kill either program, or have a writer that may not wait close the   *)
(*     connection because the ring buffer is full.                         *)
(* A writer in Waiters sleeps when the ring buffer is full. The others     *)
(* close the connection.                                                   *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets
CONSTANTS Writers, Waiters, Slots, Messages,
    InOrder,         \* TRUE: a write is seen before the thread's next read (memory_order_seq_cst)
    MarkAfterMessage,\* TRUE: a mark is never seen before the message it marks (a release store)
    LookAgain, Spurious
Reader == "reader"
Threads == Writers \cup {Reader}
Empty == <<"empty", 0>>
Total == Cardinality(Writers) * Messages
VARIABLES reserved, slot, mark, readTo, flag, buffer, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due
vars == <<reserved, slot, mark, readTo, flag, buffer, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>
Go(t, step) == pc' = [pc EXCEPT ![t] = step]
Idx(p) == p % Slots

Init ==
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
    /\ UNCHANGED <<reserved, signal, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>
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
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, pc, sent, pos, saw, next, got, received, tell, told, order>>
WakeForNothing(t) ==
    /\ Spurious /\ ~signal[t] /\ pc[t] = "asleep"
    /\ signal' = [signal EXCEPT ![t] = TRUE]
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, pc, sent, pos, saw, next, got, received, tell, died, told, order, due>>

LookAtQueue(t) ==
    /\ pc[t] = "queue"
    /\ told' = [told EXCEPT ![t] = died # "none"]
    /\ Go(t, IF t \in Writers /\ (died # "none" \/ sent[t] = Messages) THEN "stopped" ELSE "look")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, order, due>>

\* ---- A writer
WLook(w) ==
    /\ pc[w] = "look" /\ MayRead(w)
    /\ saw' = [saw EXCEPT ![w] = reserved]
    /\ Go(w, "room")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, next, got, received, tell, died, told, order, due>>
WRoom(w) ==
    /\ pc[w] = "room" /\ MayRead(w)
    /\ IF saw[w] < readTo + Slots THEN Go(w, "reserve") /\ UNCHANGED <<died, due, signal>>
       ELSE IF w \in Waiters THEN Go(w, "set_flag") /\ UNCHANGED <<died, due, signal>>
       ELSE /\ buffer[w] = <<>> /\ Go(w, "stopped")
            /\ IF died = "none" THEN End("closed", {}) ELSE UNCHANGED <<died, due, signal>>
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, told, order>>
WReserve(w) ==
    /\ pc[w] = "reserve"
    /\ IF reserved = saw[w]
       THEN reserved' = reserved + 1 /\ pos' = [pos EXCEPT ![w] = reserved] /\ order' = Append(order, <<w, sent[w] + 1>>) /\ Go(w, "write")
       ELSE UNCHANGED <<reserved, pos, order>> /\ Go(w, "look")
    /\ UNCHANGED <<slot, mark, readTo, flag, buffer, signal, sent, saw, next, got, received, tell, died, told, due>>
WWrite(w) ==
    /\ pc[w] = "write"
    /\ Put(w, <<<<"slot", Idx(pos[w]), <<w, sent[w] + 1>>>>, <<"mark", Idx(pos[w]), pos[w] + 1>>>>)
    /\ sent' = [sent EXCEPT ![w] = @ + 1]
    /\ Go(w, "see_flag")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, signal, pos, saw, next, got, received, tell, died, told, order, due>>
WSeeFlag(w) ==
    /\ pc[w] = "see_flag" /\ MayRead(w)
    /\ signal' = IF flag[Reader] THEN [signal EXCEPT ![Reader] = TRUE] ELSE signal
    /\ Go(w, "queue")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, died, told, order, due>>
WLookAgain(w) ==
    /\ pc[w] = "look_again" /\ MayRead(w)
    /\ Go(w, IF reserved < readTo + Slots THEN "clear_flag" ELSE "asleep")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>

\* ---- The reader
RLook ==
    /\ pc[Reader] = "look" /\ MayRead(Reader)
    /\ IF mark[Idx(next)] = next + 1 THEN got' = slot[Idx(next)] /\ Go(Reader, "tell")
       ELSE UNCHANGED got /\ Go(Reader, IF told[Reader] THEN "stopped" ELSE "set_flag")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, received, tell, died, told, order, due>>
RTell ==
    /\ pc[Reader] = "tell"
    /\ received' = Append(received, got) /\ next' = next + 1 /\ got' = Empty
    /\ Put(Reader, <<<<"readTo", 0, next + 1>>>>)
    /\ Go(Reader, "see_used")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, signal, sent, pos, saw, tell, died, told, order, due>>
RSeeUsed ==
    /\ pc[Reader] = "see_used" /\ MayRead(Reader)
    /\ tell' = IF 2 * (reserved - next) <= Slots THEN Waiters ELSE {}
    /\ Go(Reader, "see_flags")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, died, told, order, due>>
RSeeFlags ==
    /\ pc[Reader] = "see_flags"
    /\ IF tell = {} THEN Go(Reader, "queue") /\ UNCHANGED <<tell, signal>>
       ELSE \E w \in tell : tell' = tell \ {w} /\ signal' = (IF flag[w] THEN [signal EXCEPT ![w] = TRUE] ELSE signal) /\ UNCHANGED pc
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, died, told, order, due>>
RLookAgain ==
    /\ pc[Reader] = "look_again" /\ MayRead(Reader)
    /\ Go(Reader, IF mark[Idx(next)] = next + 1 THEN "clear_flag" ELSE "asleep")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>

\* ---- Both
SetFlag(t) ==
    /\ pc[t] = "set_flag" /\ Put(t, <<<<"flag", t, TRUE>>>>) /\ Go(t, IF LookAgain THEN "look_again" ELSE "asleep")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>
Wake(t) ==
    /\ pc[t] = "asleep" /\ signal[t] /\ signal' = [signal EXCEPT ![t] = FALSE] /\ Go(t, "clear_flag")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, buffer, sent, pos, saw, next, got, received, tell, died, told, order, due>>
ClearFlag(t) ==
    /\ pc[t] = "clear_flag" /\ Put(t, <<<<"flag", t, FALSE>>>>) /\ Go(t, "queue")
    /\ UNCHANGED <<reserved, slot, mark, readTo, flag, signal, sent, pos, saw, next, got, received, tell, died, told, order, due>>

Step(t) ==
    /\ Alive(t)
    /\ \/ LookAtQueue(t) \/ SetFlag(t) \/ Wake(t) \/ ClearFlag(t)
       \/ t \in Writers /\ (WLook(t) \/ WRoom(t) \/ WReserve(t) \/ WWrite(t) \/ WSeeFlag(t) \/ WLookAgain(t))
       \/ t = Reader /\ (RLook \/ RTell \/ RSeeUsed \/ RSeeFlags \/ RLookAgain)
Next == (\E t \in Threads : Step(t) \/ Seen(t) \/ WakeForNothing(t)) \/ Die("reader", {Reader}) \/ Die("writers", Writers)
Spec == Init /\ [][Next]_vars /\ \A t \in Threads : WF_vars(Step(t)) /\ WF_vars(Seen(t))

InOrderAndWhole == Len(received) <= Len(order) /\ \A i \in 1..Len(received) : received[i] = order[i]
NothingCompleteLeftBehind == pc[Reader] = "stopped" => Len(received) >= due
Quiet(t) == buffer[t] = <<>> /\ pc[t] # "see_flag"
ReaderNeverForgotten ==
    ~(died = "none" /\ pc[Reader] = "asleep" /\ ~signal[Reader] /\ buffer[Reader] = <<>> /\ mark[Idx(next)] = next + 1 /\ \A w \in Writers : Quiet(w))
WriterNeverForgotten ==
    ~(/\ died = "none" /\ \E w \in Waiters : pc[w] = "asleep" /\ ~signal[w] /\ buffer[w] = <<>>
      /\ pc[Reader] = "asleep" /\ ~signal[Reader] /\ buffer[Reader] = <<>> /\ reserved = next)
EveryMessageTaken == <>(died # "none" \/ Len(received) = Total)
EndIsNoticed == (died # "none") ~> \A t \in Threads : ~Alive(t) \/ pc[t] = "stopped"
=============================================================================
