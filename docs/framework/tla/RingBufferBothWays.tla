------------------------- MODULE RingBufferBothWays -------------------------
(***************************************************************************)
(* Commands going one way and reports the other, each through a ring      *)
(* buffer of its own, to check that the two directions never wait for one *)
(* another for ever.                                                       *)
(*                                                                         *)
(* The sequencer's own thread takes reports and sends new commands. If the *)
(* ring buffer for commands is full it closes the connection. Another      *)
(* thread of the sequencer first sends the commands of a catch-up, and     *)
(* waits for room. The engine takes a command, and sends from one to       *)
(* MostReports reports for it before it takes another. It takes no command *)
(* while PauseAt reports or more have not been taken. If the ring buffer   *)
(* for reports is full it closes the connection.                           *)
(*                                                                         *)
(* Messages are only counted here, and a thread that waits is woken as     *)
(* soon as it can go on. RingBuffer.tla and RingBufferSleep.tla check      *)
(* those parts.                                                            *)
(***************************************************************************)
EXTENDS Naturals
CONSTANTS CommandSlots, ReportSlots, CatchUp, New, MostReports, PauseAt,
    SequencerNeverWaits, \* TRUE: the thread that takes reports closes the connection when it cannot send. FALSE: it waits for room
    EngineNeverWaits     \* TRUE: the engine closes the connection when it cannot send. FALSE: it waits for room
VARIABLES commands, reports, catchUpLeft, newLeft, answering, applied, sequencerWaits, closedBy
vars == <<commands, reports, catchUpLeft, newLeft, answering, applied, sequencerWaits, closedBy>>
Open == closedBy = "nobody"
Init ==
    /\ commands = 0 /\ reports = 0 /\ catchUpLeft = CatchUp /\ newLeft = New /\ answering = 0 /\ applied = 0
    /\ sequencerWaits = FALSE /\ closedBy = "nobody"
CatchUpSends ==
    /\ Open /\ catchUpLeft > 0 /\ commands < CommandSlots
    /\ commands' = commands + 1 /\ catchUpLeft' = catchUpLeft - 1
    /\ UNCHANGED <<reports, newLeft, answering, applied, sequencerWaits, closedBy>>
SequencerSends == \* new commands only after the catch-up
    /\ Open /\ catchUpLeft = 0 /\ newLeft > 0
    /\ IF commands < CommandSlots
       THEN commands' = commands + 1 /\ newLeft' = newLeft - 1 /\ sequencerWaits' = FALSE /\ UNCHANGED closedBy
       ELSE /\ UNCHANGED <<commands, newLeft>>
            /\ IF SequencerNeverWaits THEN closedBy' = "sequencer" /\ UNCHANGED sequencerWaits
               ELSE sequencerWaits' = TRUE /\ UNCHANGED closedBy
    /\ UNCHANGED <<reports, catchUpLeft, answering, applied>>
SequencerTakes ==
    /\ Open /\ ~sequencerWaits /\ reports > 0 /\ reports' = reports - 1
    /\ UNCHANGED <<commands, catchUpLeft, newLeft, answering, applied, sequencerWaits, closedBy>>
EngineTakes ==
    /\ Open /\ answering = 0 /\ commands > 0 /\ reports < PauseAt
    /\ commands' = commands - 1 /\ applied' = applied + 1 /\ answering' \in 1..MostReports
    /\ UNCHANGED <<reports, catchUpLeft, newLeft, sequencerWaits, closedBy>>
EngineSends ==
    /\ Open /\ answering > 0
    /\ IF reports < ReportSlots THEN reports' = reports + 1 /\ answering' = answering - 1 /\ UNCHANGED closedBy
       ELSE EngineNeverWaits /\ closedBy' = "engine" /\ UNCHANGED <<reports, answering>>
    /\ UNCHANGED <<commands, catchUpLeft, newLeft, applied, sequencerWaits>>
Next == CatchUpSends \/ SequencerSends \/ SequencerTakes \/ EngineTakes \/ EngineSends
Spec == Init /\ [][Next]_vars /\ WF_vars(CatchUpSends) /\ WF_vars(SequencerSends) /\ WF_vars(SequencerTakes)
             /\ WF_vars(EngineTakes) /\ WF_vars(EngineSends)
Finished == applied = CatchUp + New /\ answering = 0 /\ reports = 0
NeverStopsForEver == <>(Finished \/ ~Open)
\* Holds when the ring buffer for reports has room for PauseAt - 1 + MostReports.
ReportsAlwaysHaveRoom == closedBy # "engine"
\* A catch-up never closes the connection, however slow the engine is.
CatchUpNeverCloses == catchUpLeft > 0 => Open
=============================================================================
