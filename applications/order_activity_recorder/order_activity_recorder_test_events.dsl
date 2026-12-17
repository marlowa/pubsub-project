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
#  aside for applications' test events, and so are 247 and 249 to 254,
#  beyond it.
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
    bool   lease_ran_out           # whether its lease ran out after the end-of-day end, while it went on leading to finish the day
end

# ------------------------------------------------------------
#  Why the recorder replaced its producer (ProducerReplaced).
# ------------------------------------------------------------
enum ProducerReplacedBecause : i8 {
    ProducerBroken = 1           # the producer refused an event because it is broken
    EventNotStored = 2           # the producer said that an event it had accepted was not stored
    ConfirmationTooSlow = 3      # the oldest event handed over waited longer than confirmation_timeout to be confirmed
}

# ------------------------------------------------------------
#  249 -- ProducerReplaced
#  The recorder replaced its producer, and publishes again after the
#  last event stored, once the new one says what that is. Sent when it
#  says so in its Quill log.
# ------------------------------------------------------------
message ProducerReplaced (id=249, version=1)
    ProducerReplacedBecause because   # why
    i64    seq_no                     # the event refused or not stored; -1 when the confirmation was too slow
    i64    unconfirmed                # how many events had not been confirmed
end

# ------------------------------------------------------------
#  250 -- ReadingChanged
#  The recorder stopped reading records from the publisher, because it
#  holds its limit of unconfirmed events or has events waiting to be
#  handed over, or started reading again.
# ------------------------------------------------------------
message ReadingChanged (id=250, version=1)
    bool   reading                    # false when it stopped
    i64    after_record               # the last record read
    i64    unconfirmed                # how many events had not been confirmed
end

# ------------------------------------------------------------
#  Why publishing stopped at an event (PublishingStopped).
# ------------------------------------------------------------
enum PublishingStoppedBecause : i8 {
    TooLarge = 1                 # the event is larger than the topic accepts
    NotAnExecutionReport = 2     # the record is not an execution report that decodes
    LaterTradingDay = 3          # the last event stored is of a later trading day than the venue's
}

# ------------------------------------------------------------
#  251 -- PublishingStopped
#  The recorder publishes nothing after an event, because trying again
#  cannot help and no event may be left out, until somebody puts right
#  what is wrong and restarts it. Sent when it says so in its Quill log.
# ------------------------------------------------------------
message PublishingStopped (id=251, version=1)
    PublishingStoppedBecause because  # why
    i64    seq_no                     # the event or record it stopped at; for LaterTradingDay, the last event stored
    i32    trading_day                # for LaterTradingDay, the trading day of the last event stored; otherwise the venue's
end

# ------------------------------------------------------------
#  What the external messaging system said of the last event stored
#  (LastStoredEventFound).
# ------------------------------------------------------------
enum LastStoredEvent : i8 {
    NoEventStored = 1            # the topic holds no event
    EventStored = 2              # the topic's last event is the one named
    CannotSay = 3                # the system could not say; the recorder asks again every retry_delay
}

# ------------------------------------------------------------
#  252 -- LastStoredEventFound
#  What the external messaging system said when the recorder asked for
#  the last event stored, before publishing. CannotSay is sent when the
#  reason differs from the last one, as the Quill log says it.
# ------------------------------------------------------------
message LastStoredEventFound (id=252, version=1)
    LastStoredEvent found             # what it said
    i32    trading_day                # for EventStored, the event's trading day; otherwise 0
    i64    seq_no                     # for EventStored, the event's sequence number; otherwise 0
end

# ------------------------------------------------------------
#  Why the producer refused an event that is tried again
#  (EventRefused).
# ------------------------------------------------------------
enum EventRefusedBecause : i8 {
    UnknownTopic = 1             # the topic does not exist
    ProducerFull = 2             # the producer holds its limit of unconfirmed events
}

# ------------------------------------------------------------
#  253 -- EventRefused
#  The producer refused an event, which is tried again every
#  retry_delay. Sent when the reason differs from the last refusal's, as
#  the Quill log says it.
# ------------------------------------------------------------
message EventRefused (id=253, version=1)
    EventRefusedBecause because       # why
    i64    seq_no                     # the event refused
end

# ------------------------------------------------------------
#  254 -- ExternalConnectionChanged
#  The producer connected to the external messaging system, or lost
#  its connection.
# ------------------------------------------------------------
message ExternalConnectionChanged (id=254, version=1)
    bool   connected                  # false when the connection was lost
end
