# ============================================================
#  Order activity recorder test events -- message definitions
# ============================================================
#
#  The recorder's own test events, for the venue's ideas the library
#  does not name. They travel on the same connection as the library's
#  test events (pubsub_itc_fw/test_events.dsl), sent by the recorder's
#  TestEventChannel, and only when a test started the recorder with a
#  [test_events] section. The design is docs/availability/test_events.md.
#
#  None is sent for each order.
#
#  Message id 209 is the recorder's, within the range 170 to 229 set
#  aside for applications' test events, and so is 247, beyond it.
# ============================================================

# ------------------------------------------------------------
#  209 -- StoringChanged
#  The recorder told a person, in its Quill log, that it has been
#  unable to store events in the external messaging system for as long
#  as it is configured to allow, or that it can again. One that does not
#  lead has nothing to store, and says the same of its connection.
# ------------------------------------------------------------
message StoringChanged (id=209, version=1)
    bool   able       # false when it was told that events cannot be stored
    bool   leading    # whether this instance leads
    string why        # what is wrong; empty when able
end

# ------------------------------------------------------------
#  247 -- RecorderStoppedForTheEndOfDay
#  The recorder is stopping for the end of the trading day
#  (docs/pubsub/oar_external_stream.md, section 13.6). Sent just before
#  it stops. The leading instance stops once every execution report of
#  the day is finished with, or once end_of_day_wait has passed, when it
#  has also told a person at Critical that the day's external record is
#  incomplete. The instance that does not lead stops at once.
# ------------------------------------------------------------
message RecorderStoppedForTheEndOfDay (id=247, version=1)
    bool   leading                 # whether this instance led when it stopped
    bool   reported_incomplete     # true when it told a person that the day's external record is incomplete
    i64    confirmed_through       # the last event the external messaging system confirmed
    i64    last_execution_report   # the day's last execution report, as the end-of-day begin named it; -1 if no begin arrived
end
