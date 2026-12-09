# ============================================================
#  Topic Pub/Sub Protocol -- PDU Definitions
# ============================================================
#
#  GLOSSARY
#  --------
#  cursor: a sequence number marking how far a subscriber has consumed
#  the published records. A subscriber presenting cursor N has already
#  received and processed all records with seq_no <= N and wishes to
#  receive records with seq_no > N next. The publisher uses each
#  subscriber's cursor to decide which old WAL segments are safe to
#  delete: no segment may be deleted while it still contains records
#  that any connected subscriber has not yet consumed.
#
#  DESIGN RATIONALE
#  ----------------
#  MEP (Matching Engine Publisher) fans out WAL records to
#  connected C++ subscriber applications. Delivery uses an
#  ack-based pagination protocol: the publisher sends a page
#  of up to TOPIC_PAGE_SIZE records; the subscriber sends
#  TopicAck after processing it; the publisher sends the next
#  page immediately (catch-up) or when new records arrive
#  (live). The page_number / total_pages fields (X of Y)
#  bound the delivery semantics at the protocol level and
#  provide meaningful context for logging.
#
#  All direct topic subscribers are C++ applications because
#  they require low latency. Non-latency-sensitive downstream
#  consumers subscribe to the enterprise bus via OAR.
#
#  FAILOVER
#  --------
#  Passive (non-leader) MEP instances reply with TopicNotLeader
#  to any TopicSubscribeRequest and close the connection.
#  TopicSubscriberChannel (the client-side library component)
#  uses this as an immediate redirect signal to try the other
#  MEP endpoint, making failover transparent to the subscriber
#  application.
#
#  PDU ID range: 107-115 reserved for this protocol.
#
# ============================================================

# ------------------------------------------------------------
#  TopicRecord -- one record within a TopicPage.
#  Inner message type; not dispatched as a standalone PDU.
#  id=0 is a sentinel meaning "inner type, no PDU dispatch".
#
#  payload: the encoded message itself: an order, a cancel, an
#  execution report and so on, exactly as the sequencer recorded it.
#
#  The last three fields say who the record concerns, copied from
#  the sequencer's envelope (WalRecord, in leader_follower.dsl), so
#  that a subscriber can tell whose order an execution report
#  answers without trusting anything the member wrote in the
#  message. A drop copy service decides from them which of its
#  sessions receive a copy (docs/venue/drop_copy.md, section 6.2).
#
#  sender_comp_id:    the comp id the gateway authenticated when the
#                     member's session logged on. Absent for a record
#                     that concerns no member's session, such as a
#                     technical event, and for a publisher that does
#                     not know it.
#  origin_gateway_id: which gateway protocol the session used, the
#                     FIX gateway or the binary one; absent exactly
#                     when sender_comp_id is.
#  poss_resend:       true when the record repeats an execution report
#                     the member may already have been told about; a
#                     FIX session writes it as PossResend (97).
# ------------------------------------------------------------
message TopicRecord (id=0, version=1)
    i64             seq_no
    i16             pdu_id
    datetime_ns     wall_time_ns
    bytes           payload
    optional string sender_comp_id
    optional i16    origin_gateway_id
    bool            poss_resend
end

# ------------------------------------------------------------
#  TopicChannelRole -- which of a subscriber's two connections
#  this is. A subscriber opens two connections to the publisher's
#  single port: a Data channel (bulk record delivery) and a
#  Control channel (rare out-of-band signals: lag warnings,
#  termination, the periodic truncation cursor, heartbeat). Both
#  connections carry the same subscriber_id so the publisher can
#  correlate the pair. See docs/pubsub/flow_control.md.
# ------------------------------------------------------------
enum TopicChannelRole : i8 {
    Data    = 0
    Control = 1
}

# ------------------------------------------------------------
#  TopicPublisherRole -- what the publisher instance that sent
#  TopicNotLeader is. It has one value, because a publisher
#  sends TopicNotLeader only when it is not the leader.
# ------------------------------------------------------------
enum TopicPublisherRole : i8 {
    Follower = 1
}

# ------------------------------------------------------------
#  107 -- TopicSubscribeRequest
#  Sent by a subscriber to the publisher immediately after the
#  TCP connection is established.
#
#  subscriber_id:  label for logging and per-connection cursor
#                  tracking. Not validated against any list;
#                  the topic API is open to any C++ application.
#  topic_name:     e.g. "orders" or "execution_reports".
#  from_seq_no:    starting cursor.
#    0  = start from publisher's oldest retained WAL record.
#   -1  = start from publisher's current WAL head.
#    N  = resume from seq_no N (reconnect after disconnect).
#  role:           Data or Control (see TopicChannelRole). The
#                  publisher correlates the two by subscriber_id.
# ------------------------------------------------------------
message TopicSubscribeRequest (id=107, version=1)
    string           subscriber_id
    string           topic_name
    i64              from_seq_no
    TopicChannelRole role
end

# ------------------------------------------------------------
#  108 -- TopicSubscribeAck
#  Sent by the publisher to the subscriber after
#  TopicSubscribeRequest. Delivery of TopicPage PDUs begins
#  immediately after this PDU is sent.
#
#  accepted_from_seq_no may differ from the requested cursor
#  if the request predates the publisher's oldest retained
#  record; in that case delivery starts from the oldest
#  available record and a warning is logged.
#
#  newest_seq_no: the newest record number in the publisher's
#                 WAL when it answered, of any topic, as in
#                 TopicPage. Every record numbered at or below
#                 it was published before the subscription was
#                 accepted: the drop copy gateway marks the
#                 copies of those PossResend, because the other
#                 instance may have sent them
#                 (docs/venue/drop_copy.md, section 4.3).
# ------------------------------------------------------------
message TopicSubscribeAck (id=108, version=1)
    i64 accepted_from_seq_no
    i64 newest_seq_no
end

# ------------------------------------------------------------
#  109 -- TopicPage
#  Sent by the publisher to a subscriber to deliver a batch
#  of records.
#
#  record_count:  number of records in this page
#                 (1..TOPIC_PAGE_SIZE). Equals list length.
#                 The publisher never sends more than
#                 TOPIC_PAGE_SIZE records per page.
#  page_number:   1-based index of this page within the
#                 current delivery cycle (X in "page X of Y").
#                 Fixed for the duration of the cycle.
#  total_pages:   total pages in this delivery cycle
#                 (Y in "page X of Y"). Calculated at the
#                 start of the cycle as
#                 ceil(pending_records / TOPIC_PAGE_SIZE)
#                 and held fixed even if new records arrive
#                 mid-cycle. Both fields equal 1 during live
#                 delivery (subscriber is caught up).
#  newest_seq_no: the newest record number in the publisher's
#                 WAL when it sent the page, of any topic. A
#                 subscriber that has handled the page is this
#                 many records, less the page's last, behind the
#                 publisher: the drop copy service reports a
#                 session that falls too far behind from it
#                 (docs/venue/drop_copy.md, section 7).
#  records:       the payload. Length equals record_count.
#
#  Flow control:
#    Subscriber sends TopicAck after processing each page.
#    page_number < total_pages: publisher sends next page
#    immediately on receiving the ack (catch-up path).
#    page_number == total_pages: publisher sends next page
#    when new records arrive (live path).
# ------------------------------------------------------------
message TopicPage (id=109, version=1)
    i16               record_count
    i16               page_number
    i16               total_pages
    i64               newest_seq_no
    list<TopicRecord> records
end

# ------------------------------------------------------------
#  110 -- TopicAck
#  Sent by the subscriber after processing a TopicPage.
#  last_seq_no: seq_no of the last record processed in the
#  acknowledged page. The publisher advances this subscriber's
#  cursor to last_seq_no + 1 and considers WAL truncation.
# ------------------------------------------------------------
message TopicAck (id=110, version=1)
    i64 last_seq_no
end

# ------------------------------------------------------------
#  111 -- TopicNotLeader
#  Sent by a passive (non-leader) publisher instance
#  immediately after receiving a TopicSubscribeRequest.
#  The publisher keeps the connection and the request, and
#  answers the request with TopicSubscribeAck and pages as
#  soon as it becomes the leader. A subscriber connected to
#  both publishers of a pair waits on each, and is served by
#  whichever leads, with no connection opened or closed
#  while they keep their roles (docs/bug_list.md, BUG-0268).
#
#  publisher_role: always Follower. The message says only that
#  it was sent, but a message must have a field, because the
#  framework refuses a PDU with an empty payload.
# ------------------------------------------------------------
message TopicNotLeader (id=111, version=1)
    TopicPublisherRole publisher_role
end

# ------------------------------------------------------------
#  112 -- TopicLagged
#  Sent by the publisher on a subscriber's CONTROL channel when
#  the subscriber has fallen too far behind (its next record is
#  about to be truncated from the WAL). Best-effort courtesy: it
#  is delivered on the separate control connection, which is kept
#  nearly empty, so it arrives promptly even when the subscriber's
#  data connection is backed up. The authoritative signal is the
#  gap the subscriber detects when it resubscribes.
#
#  reason:                  human-readable reason for logging.
#  oldest_retained_seq_no:  the oldest seq_no the publisher still
#                           holds; the subscriber has a gap below
#                           this and could resume from here.
#  See docs/pubsub/flow_control.md (F3, F4).
# ------------------------------------------------------------
message TopicLagged (id=112, version=1)
    string reason
    i64    oldest_retained_seq_no
end
