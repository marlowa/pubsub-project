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
#  aside for applications' test events.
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
