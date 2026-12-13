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

# One detail of a party, such as its telephone number.
message PartySubId "One detail of a party. FIX PtysSubGrp."
    optional string party_sub_id "FIX PartySubID (tag 523)"
    optional i32 party_sub_id_type "FIX PartySubIDType (tag 803): what kind of detail this is, as FIX's own number"
end

# A party to the order, as the member described it. The venue does not check who the member names, so a consumer must not
# use this to decide whose order it is. The source and the role are FIX's own codes, not an enum of this schema, so that a
# code the venue's data dictionary does not list is published as the member sent it.
message Party "A party to the order, as the member named it. The venue has not checked it; comp_id says whose order it is."
    optional string party_id "FIX PartyID (tag 448)"
    optional string party_id_source "FIX PartyIDSource (tag 447), as FIX's own code of one character"
    optional i32 party_role "FIX PartyRole (tag 452), as FIX's own number"
    list<PartySubId> party_sub_ids "FIX NoPartySubIDs (tag 802), a repeating group"
end

message Underlying "One of the instruments that the order's instrument is made of, as the member gave it."
    optional string underlying_symbol "FIX UnderlyingSymbol (tag 311)"
    optional string underlying_security_id "FIX UnderlyingSecurityID (tag 309)"
    optional string underlying_qty "FIX UnderlyingQty (tag 879), as decimal text"
end

# A description that begins "FIX <name> (tag <number>)" says which FIX field the field holds. The build checks the name and the
# number against the FIX data dictionary, and checks that every field of the venue's new order and execution report is either
# here or listed in fix_fields_left_out.toml.
message OrderEvent (version=1) "Something that happened to an order at the venue, made from the FIX execution report that told the member of it."
    # These three together identify the event. An event published again has the same three.
    string producer_id "Which venue's recorder published the event. With trading_day and seq_no, it identifies the event"
    i32 trading_day "The venue's trading day, as yyyymmdd, such as 20261214. It is not taken from a clock"
    i64 seq_no "The venue's number for the execution report. It starts again at 1 each trading day"

    EventKind event_kind "What happened to the order. It stands for FIX's ExecType and OrdStatus"
    string order_id "FIX OrderID (tag 37): the venue's identifier for the order, unique within one trading day"
    string exec_id "FIX ExecID (tag 17): the venue's identifier for the execution report, unique within one trading day"
    string symbol "FIX Symbol (tag 55)"
    Side side "FIX Side (tag 54)"
    string leaves_qty "FIX LeavesQty (tag 151): the quantity still open after this event, as decimal text"
    string cum_qty "FIX CumQty (tag 14): the quantity executed so far, as decimal text"
    datetime_ns transact_time_ns "FIX TransactTime (tag 60): the venue's time for the event, in nanoseconds since the start of 1970, UTC"
    datetime_ns venue_time_ns "When the venue recorded the execution report, in nanoseconds since the start of 1970, UTC"

    optional string comp_id "The member whose order it is: the comp id the venue authenticated when the member logged on"

    # Present when the execution report carries them. The report of an accepted order carries every field the member sent.
    optional string cl_ord_id "FIX ClOrdID (tag 11): the member's identifier for the order, or for the request to amend or cancel it"
    optional string orig_cl_ord_id "FIX OrigClOrdID (tag 41): the member's identifier for the order before an amendment or a cancellation"
    optional string security_id "FIX SecurityID (tag 48)"
    optional string security_id_source "FIX SecurityIDSource (tag 22)"
    optional OrderType ord_type "FIX OrdType (tag 40)"
    optional string price "FIX Price (tag 44), as decimal text, as the member sent it"
    optional string stop_px "FIX StopPx (tag 99), as decimal text, as the member sent it"
    optional string order_qty "FIX OrderQty (tag 38), as decimal text"
    optional TimeInForce time_in_force "FIX TimeInForce (tag 59)"
    optional datetime_ns expire_time_ns "FIX ExpireTime (tag 126), in nanoseconds since the start of 1970, UTC"
    optional string account "FIX Account (tag 1), as the member sent it"
    optional string min_qty "FIX MinQty (tag 110), as decimal text"
    optional string max_floor "FIX MaxFloor (tag 111), as decimal text"
    optional string exec_inst "FIX ExecInst (tag 18): FIX's own codes of one character, with a space between them when there are several"
    optional string ex_destination "FIX ExDestination (tag 100)"
    optional string text "FIX Text (tag 58)"
    list<Party> parties "FIX NoPartyIDs (tag 453), a repeating group; empty when there are none"
    list<Underlying> underlyings "FIX NoUnderlyings (tag 711), a repeating group; empty when there are none"
end
