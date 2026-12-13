# -----------------------------------------------------------------------------
#  order_events.dsl
#
#  What the order activity recorder publishes to systems outside the venue, through the external messaging system.
#
#  The DSL generator makes two things from this file: the Avro schema OrderEvent.avsc, which consumers use to decode the
#  events, and the header order_events.hpp, with which the recorder encodes them. The design is in
#  docs/pubsub/oar_external_stream.md: section 4 for the event, section 5 for how it is declared, and section 6 for how it
#  may change.
#
#  Programs that belong to other people depend on these names. Once a version has been released:
#
#    - a new field goes at the end of its message, and is optional;
#    - a new enum entry goes at the end of its enum;
#    - nothing is removed, renamed, moved or given another type;
#    - the version goes up by one.
#
#  The enums here are written out, and not taken from the venue's own messages, so that a change to those messages
#  cannot change the published schema. Their entries are numbered from 0 in order, because Avro numbers them so. The
#  first, Unknown, is what a program built with an older version is given in place of an entry it does not know.
# -----------------------------------------------------------------------------

external_topic order_events {
    OrderEvent
}

# What happened to the order.
enum EventKind : i32 {
    Unknown = 0
    Added = 1        # the venue accepted the order, and it is open
    Amended = 2      # the venue changed an open order; the venue cannot amend an order yet, so none is published
    Cancelled = 3    # the order is no longer open, because the member or the venue itself cancelled it
}

# FIX Side (tag 54)
enum Side : i32 {
    Unknown = 0
    Buy = 1
    Sell = 2
    BuyMinus = 3
    SellPlus = 4
    SellShort = 5
    SellShortExempt = 6
    Undisclosed = 7
    Cross = 8
    CrossShort = 9
    CrossShortExempt = 10
    AsDefined = 11
    Opposite = 12
    Subscribe = 13
    Redeem = 14
    Lend = 15
    Borrow = 16
    SellUndisclosed = 17
}

# FIX OrdType (tag 40)
enum OrderType : i32 {
    Unknown = 0
    Market = 1
    Limit = 2
    Stop = 3
    StopLimit = 4
    MarketOnClose = 5
    WithOrWithout = 6
    LimitOrBetter = 7
    LimitWithOrWithout = 8
    OnBasis = 9
    OnClose = 10
    LimitOnClose = 11
    ForexMarket = 12
    PreviouslyQuoted = 13
    PreviouslyIndicated = 14
    ForexLimit = 15
    ForexSwap = 16
    ForexPreviouslyQuoted = 17
    Funari = 18
    MarketIfTouched = 19
    MarketWithLeftOverAsLimit = 20
    PreviousFundValuationPoint = 21
    NextFundValuationPoint = 22
    Pegged = 23
    CounterOrderSelection = 24
    StopOnBidOrOffer = 25
    StopLimitOnBidOrOffer = 26
}

# FIX TimeInForce (tag 59)
enum TimeInForce : i32 {
    Unknown = 0
    Day = 1
    GoodTillCancel = 2
    AtTheOpening = 3
    ImmediateOrCancel = 4
    FillOrKill = 5
    GoodTillCrossing = 6
    GoodTillDate = 7
    AtTheClose = 8
    GoodThroughCrossing = 9
    AtCrossing = 10
    GoodForTime = 11
    GoodForAuction = 12
    GoodForMonth = 13
}

# One detail of a party, such as its telephone number. FIX defines what each type number means (PartySubIDType, tag 803).
message PartySubId
    optional string party_sub_id
    optional i32 party_sub_id_type
end

# A party to the order, as the member described it. The venue does not check who the member names, so a consumer must not
# use this to decide whose order it is. The source and the role are FIX's own codes, not an enum of this schema, so that a
# code the venue's data dictionary does not list is published as the member sent it.
message Party
    optional string party_id
    optional string party_id_source    # FIX PartyIDSource (tag 447), one character
    optional i32 party_role            # FIX PartyRole (tag 452)
    list<PartySubId> party_sub_ids
end

message OrderEvent (version=1)
    # These three together identify the event. An event published again has the same three.
    string producer_id
    i32 trading_day                    # yyyymmdd, such as 20261214; the venue's trading day, not a date taken from a clock
    i64 seq_no                         # the venue's number for the execution report; it starts again at 1 each trading day

    EventKind event_kind
    string order_id                    # the venue's identifier for the order, unique within one trading day
    string exec_id                     # the venue's identifier for the execution report, unique within one trading day
    string symbol
    Side side
    string leaves_qty                  # the quantity still open after this event, as decimal text
    string cum_qty                     # the quantity executed so far, as decimal text
    datetime_ns transact_time_ns       # the venue's time for the event
    datetime_ns venue_time_ns          # when the venue recorded the execution report

    optional string comp_id            # the member whose order it is: the comp id the venue authenticated

    # Present when the execution report carries them.
    optional string cl_ord_id          # the member's identifier for the order
    optional string orig_cl_ord_id     # the member's identifier for the order before an amendment or a cancellation
    optional OrderType ord_type
    optional string price              # decimal text, as the member sent it
    optional string stop_px
    optional string order_qty
    optional TimeInForce time_in_force
    optional datetime_ns expire_time_ns
    optional string account
    optional string min_qty
    optional string max_floor
    optional string text
    list<Party> parties                # empty when the execution report carries none
end
