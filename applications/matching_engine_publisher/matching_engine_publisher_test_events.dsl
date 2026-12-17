# ============================================================
#  Matching engine publisher test events -- message definitions
# ============================================================
#
#  The publisher's own test events, for the venue's ideas the library
#  does not name. They travel on the same connection as the library's
#  test events (pubsub_itc_fw/test_events.dsl), sent by the publisher's
#  TestEventChannel, and only when a test started the publisher with a
#  [test_events] section. The design is docs/availability/test_events.md.
#
#  None is sent for each order.
#
#  Message ids 246 and 248 are the publisher's. The applications' test
#  events use the ids 170 to 229 and 240 to 248.
# ============================================================

# ------------------------------------------------------------
#  246 -- RecorderBacklogChanged
#  The publisher told a person, in its Quill log, that the oldest
#  execution report no order activity recorder has acknowledged is
#  older than it is configured to allow, or that the recorder has
#  caught up, or that this publisher no longer leads and so no longer
#  reports it (docs/pubsub/oar_external_stream.md, section 13.2).
# ------------------------------------------------------------
message RecorderBacklogChanged (id=246, version=1)
    bool   behind                 # true when it was told that the recorder is behind
    bool   leading                # whether this publisher leads
    i64    waited_milliseconds    # how long the oldest execution report not acknowledged had waited
    i64    acknowledged_through   # the last execution report a recorder acknowledged
    i64    newest_written         # the newest execution report written to the publisher's WAL
    bool   recorder_subscribed    # whether a recorder was subscribed to the execution_reports topic
end

# ------------------------------------------------------------
#  248 -- PublisherStoppedForTheEndOfDay
#  The publisher is stopping for the end of the trading day: the time
#  to stay up after the end-of-day end has passed and, in the leading
#  publisher of an environment that runs the order activity recorder,
#  the recorder has acknowledged the day's last execution report, or
#  has not in the time allowed, when the publisher has also told a
#  person at Critical that the day's external record is incomplete
#  (docs/pubsub/oar_external_stream.md, section 13.6). Sent just before
#  it stops.
# ------------------------------------------------------------
message PublisherStoppedForTheEndOfDay (id=248, version=1)
    bool   leading                 # whether this publisher led when it stopped
    bool   waited_for_the_recorder # whether it waited for the recorder: it led, in an environment that runs the recorder
    bool   reported_incomplete     # true when it told a person that the day's external record is incomplete
    i64    acknowledged_through    # the last execution report the recorder acknowledged
    i64    last_execution_report   # the day's last execution report
    bool   recorder_subscribed     # whether a recorder was subscribed to the execution_reports topic when the end-of-day end was written
    i64    milliseconds_after_the_end # how long after the end-of-day end was written it stopped
end
