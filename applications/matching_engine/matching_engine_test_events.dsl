# ============================================================
#  Matching engine test events -- message definitions
# ============================================================
#
#  The matching engine's own test events, for the venue's ideas the
#  library does not name. They travel on the same connection as the
#  library's test events (pubsub_itc_fw/test_events.dsl), sent by the
#  engine's TestEventChannel, and only when a test started the engine
#  with a [test_events] section. The design is
#  docs/availability/test_events.md.
#
#  The outcome of an order is sent only for the comp ids the section
#  lists in report_orders_of: the orders whose reports reach no member,
#  such as those inject_order hands straight to a sequencer, and those
#  whose check no member can make, such as that an order was applied
#  exactly once. Every other order is checked through the execution
#  reports its member receives.
#
#  Message ids 169 to 179 and 216 to 218 are the matching engine's. The
#  range 170 to 229 is set aside for applications' test events and 140
#  to 169 for the library's, which uses 140 to 152, so 169 is lent to
#  the engine. The sequencer and the FIX gateway use other ids in the
#  applications' range; no two files may use the same id, because the
#  listener refuses to start if they do.
# ============================================================

# ------------------------------------------------------------
#  What the engine did with a new order or a cancel.
# ------------------------------------------------------------
enum OrderOutcomeKind : i8 {
    Accepted = 1               # a new order was accepted and rests on the book
    RefusedDuplicate = 2       # a new order was refused: its session already has a live order with that ClOrdID
    RefusedTooLong = 3         # a new order was refused: its ClOrdID, Symbol, OrderQty or Price is longer than the book holds
    CancelRefusedTooLong = 4   # a cancel was refused: its ClOrdID or OrigClOrdID is longer than the book holds
    Cancelled = 5              # a cancel was done: the order it names is off the book
    CancelRefusedUnknown = 6   # a cancel was refused: the session holds no live order with that OrigClOrdID
    RefusedVoided = 7          # a new order was refused because a later command in the WAL voided it
    CancelRefusedVoided = 8    # a cancel was refused because a later command in the WAL voided it
    CancelRefusedMismatch = 9  # a cancel was refused: its Symbol or Side is not that of the order it names, which stays open
}

# ------------------------------------------------------------
#  170 -- OrderOutcome
#  The engine dealt with a new order or a cancel from a listed comp id.
#  Sent where the engine sends the order's execution report, so it says
#  what the member would have been told, had the report reached one.
# ------------------------------------------------------------
message OrderOutcome (id=170, version=1)
    string           comp_id          # the session's comp id
    string           cl_ord_id        # the ClOrdID of the order or cancel
    string           orig_cl_ord_id   # for a cancel, the ClOrdID of the order it names; empty for a new order
    OrderOutcomeKind outcome          # what the engine did
    bool             during_catch_up  # true when the engine dealt with it while catching up, and marked its report as a possible repeat
    i64              seq_no           # the sequence number the sequencer gave the command
end

# ------------------------------------------------------------
#  Where the engine stands in catching up from the sequencer's
#  WAL, before it may act.
# ------------------------------------------------------------
enum CatchUpStage : i8 {
    Started = 1             # it began catching up: it asked the sequencer for every record after the one it holds
    Incomplete = 2          # every record the sequencer sent arrived, but one arrived twice or the WAL ends before the engine's position: the engine asks again
    Completed = 3           # every record the sequencer sent arrived, once each and in order (R-0101)
    CurrentAndWaiting = 4   # caught up at startup, and waiting to be told whether it may lead
    RecordMissing = 5       # a record the sequencer sent never arrived: the engine stops, and rebuilds its book when it is started again
}

# ------------------------------------------------------------
#  171 -- CatchUp
#  The engine reached a stage of catching up. Sent whatever the comp
#  ids: a catch-up happens at a start or a change of leader, not for
#  each order.
# ------------------------------------------------------------
message CatchUp (id=171, version=1)
    CatchUpStage stage
    i64          through_seq_no    # Started: the last record the engine holds; otherwise the last record the sequencer sent
    i64          records_applied   # the records the engine applied in this catch-up so far
    i64          records_sent      # what the sequencer said it sent; 0 for Started
    i64          reports_sent      # the reports the engine sent members in this catch-up, each marked as a possible repeat
    i64          book_size         # the orders on the book at this stage
    i64          reports_left_out  # the reports of this catch-up not sent, because the WAL already holds them
end

# ------------------------------------------------------------
#  172 -- BookCancelled
#  The engine cancelled orders on its book and sent a cancel report
#  for each: by a CancelBook command in the WAL, written for a
#  promotion where the venue is configured to cancel then; or, by
#  its own decision, every order before halting.
# ------------------------------------------------------------
message BookCancelled (id=172, version=1)
    i64 live_orders            # the orders on the book when cancelling began
    i64 cancel_reports_sent    # the cancel reports sent, one for each order cancelled
    bool by_command            # true when a CancelBook command in the WAL did it, which a replay of the WAL does again
    i64 orders_kept            # the orders left on the book: for a command, those placed after its position
end

# ------------------------------------------------------------
#  173 -- ResumedAsLeader
#  A promoted engine finished catching up and serves again, holding
#  the orders on its book. Where it asked for the orders it inherited
#  to be cancelled, sent once it has applied that command.
# ------------------------------------------------------------
message ResumedAsLeader (id=173, version=1)
    i64 through_seq_no         # the last record it caught up to
    i64 book_size              # the orders on its book as it resumes
end

# ------------------------------------------------------------
#  Why the engine halted trading.
# ------------------------------------------------------------
enum HaltReason : i8 {
    RecoveryTooLong = 4        # no engine could be trading within the longest recovery the venue does by itself; a CancelBook cancelled the book and a TechnicalEvent halted
    DeclaredByOperator = 5     # a person halted trading; a TechnicalEvent halted, cancelling nothing
    CommandRecordNearlyFull = 6  # the sequencer's record of command identifiers is nearly full; a TechnicalEvent halted, cancelling nothing
}

# ------------------------------------------------------------
#  174 -- Halted
#  The engine halted trading: it refuses every order until a person
#  lifts the halt (R-0023).
# ------------------------------------------------------------
message Halted (id=174, version=1)
    HaltReason reason
end

# ------------------------------------------------------------
#  163 -- HaltLifted
#  The engine applied a TechnicalEvent that lifts a halt: it acts on
#  new orders again (docs/availability/voided_commands.md, section
#  6.2).
# ------------------------------------------------------------
message HaltLifted (id=163, version=1)
    i64 seq_no                 # the position of the TechnicalEvent that lifted it
end

# ------------------------------------------------------------
#  175 -- RegionUnusable
#  At startup, the engine's region holding its open orders could not
#  be used. It was kept aside and a new one started, and what it held
#  is to be established from the sequencer's record (R-0102, R-0123).
#  Found before the connection to the test can be made, so it is
#  reported when the connection is made.
# ------------------------------------------------------------
message RegionUnusable (id=175, version=1)
    string reason              # why it could not be used, as the region's own check states it
end

# ------------------------------------------------------------
#  169 -- RegionRebuilt
#  The engine's region could not be used at a start, and the WAL
#  reached the first command of the trading day, so the engine
#  rebuilt its book from the WAL and carries on with it, cancelling
#  nothing (R-0123).
# ------------------------------------------------------------
message RegionRebuilt (id=169, version=1)
    i64 through_seq_no         # the last record the rebuild applied
    i64 book_size              # the orders on the rebuilt book
end

# ------------------------------------------------------------
#  176 -- ReportsHeld
#  The engine has no connection to a sequencer to send reports on, so
#  it acts on orders and holds their reports until it has one.
# ------------------------------------------------------------
message ReportsHeld (id=176, version=1)
    i64 held                   # the reports held so far, including the one that began the holding
end

# ------------------------------------------------------------
#  Why the engine sent the reports it held.
# ------------------------------------------------------------
enum ReleaseReason : i8 {
    ConnectionMade = 1         # a connection to a sequencer for reports was made
    NowServes = 2              # it held them while becoming current, and it now serves
}

# ------------------------------------------------------------
#  177 -- ReportsReleased
#  The engine sent the reports it held.
# ------------------------------------------------------------
message ReportsReleased (id=177, version=1)
    ReleaseReason reason
    i64           count
end

# ------------------------------------------------------------
#  178 -- ReportsDiscarded
#  The engine discarded the reports it held, because they are not its
#  to send: another instance served those members.
# ------------------------------------------------------------
message ReportsDiscarded (id=178, version=1)
    i64 count
end

# ------------------------------------------------------------
#  179 -- SettingsDifferFromPeer
#  The engine learnt that its peer's settings differ from its own, so
#  that the two would apply the same commands differently. If it leads,
#  it has said that its peer may not lead.
# ------------------------------------------------------------
message SettingsDifferFromPeer (id=179, version=1)
    i64  peer_instance_id
    i64  own_region_capacity
    i64  peer_region_capacity
    bool barred_peer           # true when this instance leads and has said that its peer may not lead
    bool secrets_differ        # true when the two hold different identifier secrets
end

# ------------------------------------------------------------
#  216 -- KeptReportsSent
#  The engine is taking the lead after following the WAL, and has sent
#  the reports it kept of the commands after the last one the WAL holds
#  every report of: those the leader that went before may never have
#  had written.
# ------------------------------------------------------------
message KeptReportsSent (id=216, version=1)
    i64 count               # how many kept reports were sent
    i64 reported_through    # the last command the WAL held every report of
end

# ------------------------------------------------------------
#  217 -- FollowerCannotLead
#  The engine, following the WAL, found that it cannot be trusted to
#  lead: one of its reports differs from the leader's, or it kept more
#  reports than it has room for. It stops asking to lead, and marks its
#  region unusable so that, restarted, it rebuilds its book from the WAL.
# ------------------------------------------------------------
enum FollowerCannotLeadReason : i8 {
    ReportDiffers = 1      # the leader's report of a command differs from this engine's
    ReportNotProduced = 2  # the leader sent a report of a command that this engine did not produce
    ReportNotSent = 3      # this engine produced a report of a command that the leader did not send
    KeptReportsFull = 4    # it kept as many reports as it has room for, so it can no longer send all the WAL lacks
    AppliedVoidedCommand = 5  # it applied a command before learning that a later command in the WAL voided it
}

message FollowerCannotLead (id=217, version=1)
    i64 command                    # the command whose reports differ, or the last kept when full
    FollowerCannotLeadReason reason
end

# ------------------------------------------------------------
#  What an engine that found, on starting, that it died applying a
#  command did about it (docs/availability/voided_commands.md,
#  section 4).
# ------------------------------------------------------------
enum DiedApplyingOutcome : i8 {
    PeerAppliedIt = 1      # its peer had applied the command or a later one, so it asked for no void and applies the command
    Voided = 2             # it asked the leading sequencer to void the command, and was told of the void
    Declined = 3           # it asked the leading sequencer to void the command, and was told no: it applies the command
}

message DiedApplying (id=218, version=1)
    i64                 command        # the command it died applying
    DiedApplyingOutcome outcome
end

# ------------------------------------------------------------
#  223 -- SessionOrdersCancelled
#  The engine finished cancelling the orders of a session that ended:
#  it applied the CancelSessionOrders command that found no more of
#  them, and has sent a cancel report for each order it cancelled, by
#  that command and by those before it for the same session.
# ------------------------------------------------------------
message SessionOrdersCancelled (id=223, version=1)
    string comp_id          # the member's comp id
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    i64 seq_no              # the record in the WAL that holds the last command
    i64 orders_cancelled    # the orders this process cancelled by all of the commands, each with a report
end

# ------------------------------------------------------------
#  245 -- StoppingBecauseBarred
#  The engine has led in this process, and the leading sequencer says it
#  may not lead: it stops with a failure status, so that it comes back,
#  if it is started again, as a new process
#  (docs/availability/a_matching_engine_that_stops_working.md,
#  section 5).
# ------------------------------------------------------------
message StoppingBecauseBarred (id=245, version=1)
    i64 process_started_ns  # when this process started, nanoseconds since the Unix epoch
    i32 statement_epoch     # the epoch of the sequencer leadership that made the statement
    i64 statement_number    # the statement's number within that leadership
end

# ------------------------------------------------------------
#  255 -- RecentReportsSent
#  The engine, started again after its process died, has sent from the
#  reports it keeps beside its region those of the commands after the last
#  one the WAL holds every report of, up to the last command its region
#  says it applied: the reports that may have been on their way to the WAL
#  when the process died (docs/availability/reports_kept_in_the_region.md).
#  Sent once in a process, at its first catch-up that leads or, with high
#  availability off, at its first catch-up.
# ------------------------------------------------------------
message RecentReportsSent (id=255, version=1)
    i64  count                   # how many reports were sent
    i64  reports_in_wal_through  # the last command the WAL held every report of
    i64  region_current_to       # the last command the region said this engine had applied
    i64  complete_from           # the first command all of whose reports were still kept
    bool some_may_be_lost        # true when a command after reports_in_wal_through came before complete_from, so its reports may be lost
end
