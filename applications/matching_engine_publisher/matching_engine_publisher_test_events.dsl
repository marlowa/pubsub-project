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
#  Message id 246 is the publisher's. The applications' test events
#  use the ids 170 to 229 and 240 to 245.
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
