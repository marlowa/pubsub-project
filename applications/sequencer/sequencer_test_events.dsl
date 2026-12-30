# ============================================================
#  Sequencer test events -- message definitions
# ============================================================
#
#  The sequencer's own test events, for the venue's ideas the library
#  does not name. They travel on the same connection as the library's
#  test events (pubsub_itc_fw/test_events.dsl), sent by the
#  sequencer's TestEventChannel, and only when a test started the
#  sequencer with a [test_events] section. The design is
#  docs/availability/test_events.md.
#
#  None is sent for each order: each says that the sequencer's way of
#  handling orders changed.
#
#  Message ids 180 to 189, 210 to 215, 219 to 222, and 224 to 229 are the
#  sequencer's, within the range 170 to 229 set aside for applications'
#  test events; 216 to 218 are the matching engine's. That range is full,
#  so the sequencer's further events take 240 to 244, and 256 and 257, which
#  no other message definition in the project uses. No two files may use the same id: the
#  listener refuses to start if they do.
# ============================================================

# ------------------------------------------------------------
#  180 -- HeldOrdersFull
#  The leader's storage for orders waiting for the follower to
#  acknowledge them is full. Later orders wait in the WAL instead, and
#  are sent to the matching engine from there when they are released.
# ------------------------------------------------------------
message HeldOrdersFull (id=180, version=1)
    i64 first_unheld_seq_no    # the first order that waits in the WAL rather than in the storage
end

# ------------------------------------------------------------
#  181 -- EngineServedFromWal
#  Orders that waited in the WAL are released, and the sequencer's
#  reading thread sends them to the matching engine from the WAL.
# ------------------------------------------------------------
message EngineServedFromWal (id=181, version=1)
    i32 engine_connection      # the framework's id for the connection to the matching engine
    i64 after_seq_no           # the reading thread sends every order after this one
end

# ------------------------------------------------------------
#  182 -- EngineHandedOver
#  The reading thread has sent the matching engine every order it
#  lacked, and orders go to it from the sequencer's own thread again.
# ------------------------------------------------------------
message EngineHandedOver (id=182, version=1)
    i32  engine_connection     # the framework's id for the connection to the matching engine
    i64  through_seq_no        # the last order the reading thread sent
    i64  records_sent          # how many it sent
    bool answered_catch_up     # true when the engine had asked to be caught up; false when it was sent orders that waited in the WAL
end

# ------------------------------------------------------------
#  183 -- CheckingLogForRepeats
#  Once in each leadership: the first command that may already be in the
#  WAL arrived, and the replicated WAL began proving such commands exactly,
#  by reading the record at the position its record of command identifiers
#  gives, or by searching the WAL.
# ------------------------------------------------------------
message CheckingLogForRepeats (id=183, version=1)
    i64 last_record            # the last record in the WAL when it began
end

# ------------------------------------------------------------
#  184 -- ReportDroppedGatewayNotConnected
#  An execution report could not be sent, because the gateway instance
#  it is for is not connected.
# ------------------------------------------------------------
message ReportDroppedGatewayNotConnected (id=184, version=1)
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    i16 gateway_instance
    i64 seq_no              # the report's sequence number
end

# ------------------------------------------------------------
#  185 -- SessionUnboundRecorded
#  A gateway said a member's session is no longer bound to it. Its
#  reports have nowhere to go until it binds again.
# ------------------------------------------------------------
message SessionUnboundRecorded (id=185, version=1)
    string comp_id
    i16    gateway_protocol
    i16    gateway_instance
    i32    connection       # the gateway's id for the member's connection
end

# ------------------------------------------------------------
#  186 -- UndeliveredReportsSent
#  A member's session bound again, and the sequencer sent it the reports
#  produced while it had no connection.
# ------------------------------------------------------------
message UndeliveredReportsSent (id=186, version=1)
    string comp_id
    i16    gateway_protocol
    i64    count            # the reports sent
end

# ------------------------------------------------------------
#  200 -- MemberCaughtUp
#  A member has been sent, from the WAL, every report it was behind by,
#  and its reports are sent live from now on.
# ------------------------------------------------------------
message MemberCaughtUp (id=200, version=1)
    string comp_id
    i16    gateway_protocol
    i64    held             # the reports held during its last round from the WAL, and sent after it
end

# ------------------------------------------------------------
#  187 -- ReplayAnswered
#  The leader answered a gateway's request for a session's reports,
#  sent to replay a member's resend.
# ------------------------------------------------------------
message ReplayAnswered (id=187, version=1)
    i64    request_id      # the gateway's identifier for the request
    string comp_id
    i64    records         # the reports sent in answer
    bool   truncated       # true when the answer stopped at the sequencer's cap on records
end

# ------------------------------------------------------------
#  188 -- ReplayDeclined
#  A sequencer that does not lead declined a request for a session's
#  reports: only the leader answers.
# ------------------------------------------------------------
message ReplayDeclined (id=188, version=1)
    i64    request_id
    string comp_id
end

# ------------------------------------------------------------
#  189 -- KeptReportsForwarded
#  The sequencer took the lead, and forwarded the execution reports it
#  had kept while it was not leading, each marked as a possible repeat.
#  It first discarded those the old leader said it had forwarded.
# ------------------------------------------------------------
message KeptReportsForwarded (id=189, version=1)
    i64 discarded_as_forwarded   # kept reports discarded because the old leader said it had forwarded them
    i64 forwarded                # kept reports forwarded
    i64 size_in_bytes            # the size of the reports forwarded
end

# ------------------------------------------------------------
#  210 -- SessionAnnouncedAgain
#  A gateway's link to this sequencer came up, and the gateway said that
#  a member's session established before is still connected to it. The
#  sequencer recorded where the session is connected, so that its reports
#  reach it. A sequencer that has restarted knows of no session until it
#  is told this.
# ------------------------------------------------------------
message SessionAnnouncedAgain (id=210, version=1)
    string comp_id
    i16    gateway_protocol    # 1 for FIX, 2 for binary
    i16    gateway_instance
    i32    connection          # the gateway's id for the member's connection
    bool   leading             # whether this sequencer was leading when it was told
end

# ------------------------------------------------------------
#  211 -- ReportDroppedSessionNotConnected
#  An execution report was dropped because the member's session is
#  connected to no gateway that has told this sequencer so. Sent for the
#  first report dropped for a session since it was last connected, not
#  for every report.
# ------------------------------------------------------------
message ReportDroppedSessionNotConnected (id=211, version=1)
    string comp_id
    i16    gateway_protocol    # 1 for FIX, 2 for binary
    i64    seq_no              # the report's sequence number
end

# ------------------------------------------------------------
#  212 -- ReportsHeld
#  The leading sequencer held a report for a session it does not know
#  of, because some gateway instance has not yet announced its
#  sessions. Sent for the first report held since the sessions were
#  last known, not for every report.
# ------------------------------------------------------------
message ReportsHeld (id=212, version=1)
    string comp_id                  # the session of the first report held
    i16    gateway_protocol         # 1 for FIX, 2 for binary
    i32    gateways_not_announced   # how many configured gateway instances have not announced
end

# ------------------------------------------------------------
#  213 -- HeldReportsReleased
#  Held reports were dealt with: sent, because their session was
#  announced; or dropped, because every gateway instance has announced
#  and their sessions are connected nowhere. Sent once for each session
#  whose reports were sent, and once when the sessions become known.
# ------------------------------------------------------------
message HeldReportsReleased (id=213, version=1)
    string comp_id                  # the session whose reports were sent; empty when the sessions became known
    i16    gateway_protocol         # 1 for FIX, 2 for binary; 0 when the sessions became known
    i64    sent                     # how many held reports were sent
    i64    dropped                  # how many held reports were dropped
end

# ------------------------------------------------------------
#  214 -- ReportsHeldForGateway
#  The leading sequencer held a report for a gateway instance it has no
#  connection for reports to, rather than drop it. Sent for the first
#  report held since that connection was last up, not for every report.
# ------------------------------------------------------------
message ReportsHeldForGateway (id=214, version=1)
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    i16 gateway_instance
    i64 seq_no              # the first held report's sequence number
end

# ------------------------------------------------------------
#  215 -- ReportsSentToGateway
#  The connection for reports to a gateway instance was made, and the
#  reports held for it were sent, oldest first.
# ------------------------------------------------------------
message ReportsSentToGateway (id=215, version=1)
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    i16 gateway_instance
    i64 sent                # how many held reports were sent
    i64 dropped             # how many were dropped while held, for want of room
end

# ------------------------------------------------------------
#  219 -- EngineTakesOrdersAgain
#  While the sequencer led, no matching engine took orders for a time,
#  and now one does: the orders held meanwhile are released to it. The
#  time is from when the sequencer found that no engine took orders to
#  when one was caught up to lead or announced that it leads
#  (docs/availability/voided_commands.md, section 5.2).
# ------------------------------------------------------------
message EngineTakesOrdersAgain (id=219, version=1)
    i64 without_an_engine_milliseconds   # how long no engine took orders
    i64 orders_held                      # the orders and cancels that arrived meanwhile, all of them held
    bool an_engine_led_before            # false when no engine had taken orders since this sequencer began leading, as when the venue starts
end

# ------------------------------------------------------------
#  220 -- IdentifierRefused
#  The leading sequencer refused a member's command, not marked as
#  sent again, because the WAL already holds a command with the same
#  comp id, protocol and ClOrdID. Nothing was written, and the
#  gateway was sent CommandRefused on the connection the command came
#  by (docs/availability/one_check_against_sequencing_twice.md,
#  section 4.1).
# ------------------------------------------------------------
message IdentifierRefused (id=220, version=1)
    string comp_id          # the member's comp id
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    string cl_ord_id        # the command's ClOrdID
    i64 first_seq_no        # the record in the WAL that holds the command that used the ClOrdID first
end

# ------------------------------------------------------------
#  221 -- ReportSentFromWal
#  The leading sequencer was sent again a command its WAL already
#  holds, and answered it with the first report of it the WAL holds,
#  read forward from the command and forwarded again marked as a
#  possible repeat (docs/availability/one_check_against_sequencing_twice.md,
#  section 3.3, item 1).
# ------------------------------------------------------------
message ReportSentFromWal (id=221, version=1)
    string comp_id          # the member's comp id
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    string cl_ord_id        # the command's ClOrdID
    i64 command_seq_no      # the record in the WAL that holds the command
    i64 report_seq_no       # the record in the WAL that holds the report forwarded
end

# ------------------------------------------------------------
#  222 -- SessionCancelWritten
#  A member's session did not bind again within its grace period, and
#  the leading sequencer wrote the first CancelSessionOrders command to
#  cancel its resting orders. Not sent for the commands that follow it
#  when the session has more orders than one command cancels.
# ------------------------------------------------------------
message SessionCancelWritten (id=222, version=1)
    string comp_id          # the member's comp id
    i16 gateway_protocol    # 1 for FIX, 2 for binary
    i64 seq_no              # the record in the WAL that holds the command
end

# ------------------------------------------------------------
#  224 -- EngineJudgedStopped
#  The leading sequencer judged that the matching engine orders are
#  routed to has stopped working: for as long as the stall limit it
#  applied none of the commands it had been sent, or sent none of the
#  reports it held, while staying connected. The sequencer stops
#  counting it as taking orders
#  (docs/availability/a_matching_engine_that_stops_working.md,
#  section 4.2).
# ------------------------------------------------------------
message EngineJudgedStopped (id=224, version=1)
    i64 engine_instance                  # the instance the sequencer last heard announce that it leads, 0 if none
    i32 engine_epoch                     # the epoch it announced it leads in
    bool stopped_applying                # true: it applied no command; false: it sent no report it held
    i64 without_progress_milliseconds    # how long it made no progress
    i64 highest_command_sent             # the highest sequence number of a command sent to it
end

# ------------------------------------------------------------
#  225 -- EngineLongestWithoutProgress
#  The longest the leading sequencer has seen the engine orders are
#  routed to go without progress while it had work has grown. Sent
#  only when that grows, so seldom, and read by the scenarios that
#  measure how long a healthy engine pauses, from which the stall
#  limit is chosen
#  (docs/availability/a_matching_engine_that_stops_working.md,
#  section 4.4).
# ------------------------------------------------------------
message EngineLongestWithoutProgress (id=225, version=1)
    i64 longest_milliseconds             # the longest time without progress seen since the sequencer started
end

# ------------------------------------------------------------
#  226 -- EngineRoundWithoutProgress
#  One round of the leading sequencer's judgement of the engine orders
#  are routed to: once a second, while it leads and an engine takes
#  orders. It says what
#  the round showed, so that a long time without progress in a working
#  venue can be explained: whether the sequencer's own rounds started
#  late, whether the engine's answer was late or missing, or whether
#  the engine's positions did not move
#  (docs/availability/a_matching_engine_that_stops_working.md,
#  section 4.4).
# ------------------------------------------------------------
message EngineRoundWithoutProgress (id=226, version=1)
    i64 applying_without_progress_milliseconds   # how long the time without applying a command has run, 0 if it is not running
    i64 sending_without_progress_milliseconds    # how long the time without sending a report has run, 0 if it is not running
    i64 gap_since_previous_round_milliseconds    # from the start of the round before to the start of the round judged
    bool answered                                # whether the answer to the round's query arrived before the next round started
    i64 answer_delay_milliseconds                # from the query to this thread taking the answer, if it arrived
    i64 highest_applied                          # the answer: the highest command the engine has applied
    i32 reports_sent_epoch                       # the answer: the epoch of the last report sent
    i64 reports_sent_through                     # the answer: the number of the last report sent
    i64 reports_held                             # the answer: the reports the engine holds
    i64 highest_command_sent                     # the highest command the sequencer had sent the engine when the round started
    bool unread_from_engine                      # whether the sequencer had unread messages from an engine when it judged the round
    i64 ended_after_milliseconds                 # how long a time had run when this round stopped it, 0 if it stopped none
end

# ------------------------------------------------------------
#  227 -- EngineMayLeadAgain
#  The leading sequencer withdrew its statement that a matching engine
#  may not lead: the process it barred has gone, a new process answers
#  for that engine, and the other engine leads
#  (docs/availability/a_matching_engine_that_stops_working.md,
#  section 5).
# ------------------------------------------------------------
message EngineMayLeadAgain (id=227, version=2)
    i64 engine_instance                  # the engine that may lead again
    i64 barred_process_started_ns        # when the process it barred started, nanoseconds since the Unix epoch; 0 if that process never said
    i64 process_started_ns               # when the process that answers for the engine now started
    i64 leading_engine_instance          # the other engine, which leads
end

# ------------------------------------------------------------
#  228 -- FollowingEngineStopped
#  The matching engine that follows has applied nothing for as long as
#  the stall limit while the engine that leads moved on: the venue has
#  no working standby engine. A loss of resilience, not of service: the
#  leading engine goes on serving, and no statement is made
#  (docs/availability/a_matching_engine_that_stops_working.md,
#  section 6, decision 7).
# ------------------------------------------------------------
message FollowingEngineStopped (id=228, version=1)
    i64 engine_instance                  # the engine that follows, as far as the sequencer knows; 0 if it does not know
    i64 without_progress_milliseconds    # how long it made no progress
    i64 leading_engine_applied           # the highest command the leading engine has applied
end

# ------------------------------------------------------------
#  229 -- FollowingEngineWorking
#  The matching engine that follows, judged to have stopped, applies
#  commands again: the venue has a working standby engine again.
# ------------------------------------------------------------
message FollowingEngineWorking (id=229, version=1)
    i64 engine_instance                  # the engine that follows, as far as the sequencer knows; 0 if it does not know
end

# ------------------------------------------------------------
#  240 -- SecondCancelRefused
#  The leading sequencer refused a member's cancel because a cancel
#  for the same order was already received, so this one could do
#  nothing. Nothing was written, and the gateway was sent
#  CommandRefused with the reason CancelAlreadyReceived on the
#  connection the cancel came by
#  (docs/availability/the_record_of_commands_never_stops_trading.md,
#  section 3.2).
# ------------------------------------------------------------
message SecondCancelRefused (id=240, version=1)
    string comp_id # the member's comp id
    i16 gateway_protocol # 1 for FIX, 2 for binary
    string cl_ord_id # the refused cancel's ClOrdID
    string orig_cl_ord_id # the ClOrdID of the order it names
end

# ------------------------------------------------------------
#  241 -- FirmShareReported
#  The leading sequencer wrote a new order that took its firm to three
#  quarters, nine tenths or all of its share of new orders for the
#  day; at its share, the firm's further new orders are refused
#  (docs/availability/the_record_of_commands_never_stops_trading.md,
#  section 5).
# ------------------------------------------------------------
message FirmShareReported (id=241, version=1)
    string firm_id # the firm; for a comp id the file of shares does not name, the comp id
    i64 placed # the new orders the firm has placed today
    i64 share # the firm's share
    i32 percent # 75, 90 or 100
end

# ------------------------------------------------------------
#  242 -- FirmShareRefused
#  The leading sequencer refused a new order because its firm has
#  placed its share today. Nothing was written, and the gateway was
#  sent CommandRefused with the reason FirmShareReached.
# ------------------------------------------------------------
message FirmShareRefused (id=242, version=1)
    string comp_id # the member's comp id
    string cl_ord_id # the refused order's ClOrdID
end

# ------------------------------------------------------------
#  243 -- CommandRecordReported
#  The leading sequencer wrote a record that took its record of
#  command identifiers to three quarters or nine tenths of its
#  entries (docs/availability/the_record_of_commands_never_stops_trading.md,
#  section 6).
# ------------------------------------------------------------
message CommandRecordReported (id=243, version=1)
    i64 entries # the entries the record holds
    i64 capacity # the most it can hold
    i32 percent # 75 or 90
    string largest_firms # the firms that have placed the most new orders today, with how many each, most first
end

# ------------------------------------------------------------
#  244 -- CommandRecordHaltWritten
#  The room left in the record of command identifiers fell to the
#  matching engine's open-order capacity, and the leading sequencer
#  wrote a TechnicalEvent halting trading with the reason
#  CommandRecordNearlyFull. The halt cannot be lifted that day.
# ------------------------------------------------------------
message CommandRecordHaltWritten (id=244, version=1)
    i64 seq_no # the TechnicalEvent's position
    i64 entries # the entries the record holds
    i64 capacity # the most it can hold
    i64 open_orders_capacity # the most orders that can be resting at once, each of which still has room for its cancel
end

# ------------------------------------------------------------
#  256 -- GatewayOutageBegan
#  The leading sequencer told an operator, in its Quill log at
#  Critical, that no instance of one protocol's gateway has been up for
#  longer than [recovery] gateway_outage_alarm_after_seconds
#  (docs/availability/gateway_ha.md). Sent once for each outage.
# ------------------------------------------------------------
message GatewayOutageBegan (id=256, version=1)
    i16 protocol # which protocol, from fix_common/GatewayIds.hpp
    i64 instances # how many instances of its gateway are configured
    i64 milliseconds_down # how long none had been up
    i64 sessions # how many members' sessions ended when the last instances were lost
end

# ------------------------------------------------------------
#  257 -- GatewayOutageEnded
#  An instance of the protocol's gateway is up again, after a
#  GatewayOutageBegan from the same sequencer, and an operator was told.
# ------------------------------------------------------------
message GatewayOutageEnded (id=257, version=1)
    i16 protocol # which protocol, from fix_common/GatewayIds.hpp
    i64 milliseconds_down # how long none was up
end

# ------------------------------------------------------------
#  258 -- RecordCannotBeServed
#  A record in the WAL cannot be read, so the component asking to be
#  caught up is not sent it or anything after it, and is not told that it
#  has caught up (docs/availability/following_the_wal.md, section 3.2).
#  Sent each time a component asks and is refused.
# ------------------------------------------------------------
message RecordCannotBeServed (id=258, version=1)
    i64  seq_no        # the record's number
    bool said_as_error # true the first time a component of this kind is refused at this record, which is written to the Quill log as an Error; false after that
end
