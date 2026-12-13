# Another cancel after the matching engine refuses one {#another_cancel_after_a_refusal}

**Status: proposed.** This is the design for letting a member cancel an order when its earlier request to cancel that order was
refused and the order is still open. Section 8 lists what has to be decided.

## 1. The problem

The matching engine refuses a request to cancel whose `Symbol` or `Side` is not the order's, and leaves the order open (R-0236). The
member corrects the mistake and sends another request. That one never reaches the matching engine: the sequencer refuses it, with the
text "a cancel for this order was already received". Every later request for that order is refused in the same way. The order can
still trade, and the member has no way to cancel it for the rest of the trading day, except by disconnecting if it asked for its
orders to be cancelled when it disconnects.

The sequencer's rule is in section 3.2 of
[the_record_of_commands_never_stops_trading.md](the_record_of_commands_never_stops_trading.md). The sequencer keeps a table, in
memory, of the identifiers of the day's commands, so that no command is written to the WAL twice. The table is made once, at a size
set in the configuration, with room for two entries for each new order: the order, and one cancel. The entry of an order that has a
cancel is marked, and a further cancel for that order is refused without being written. This is what stops a member from filling the
table by sending cancels. The rule rests on the statement that a second cancel can do nothing, because an order can be cancelled only
once. That is untrue when the first cancel was refused and the order is still open.

**Three refusals leave an order open:**

| Why the matching engine refused the cancel | What the engine is in afterwards |
|---|---|
| The `Symbol` or `Side` is not the order's | Working normally |
| A C++ exception was thrown while the cancel was applied, before anything changed | Working normally |
| Applying the cancel killed an engine, so the venue voided it ([voided_commands.md](voided_commands.md), section 4) | Restarted |

## 2. What the design does, in brief

1. When the matching engine refuses a cancel for the first or second reason, the sequencer removes the **mark** from the order's entry.
   The order can then be sent another cancel.
2. **The refused cancel keeps its own entry.** It is still a command the WAL holds, so it must still be recognised if it arrives
   again.
3. Each refused cancel that frees its order in this way uses one entry that the table's size did not allow for. So it **counts as one
   new order against the firm's share** of the table. A firm that has used its whole share gets no more, so the table still cannot be
   filled.
4. Whether the order was freed is **written into the WAL**, in the record of the refusal. The follower, and a sequencer that rebuilds
   its table after a restart, do what the record says, and so hold the same table as the leader.

## 3. Why the refused cancel keeps its entry

Removing the entry would keep the table small with no need for a count. It would break principle V7 of
[design_principles.md](../design_principles.md), that a command is placed in the WAL at most once.

A gateway sends again every command it has had no answer to when the leading sequencer changes. Suppose the engine has refused a
cancel, its refusal is in the WAL, and the leader dies before the gateway receives it. The gateway sends the cancel to the new leader.
With its entry removed, the new leader would not recognise it and would write it a second time. The engine would then answer one
request twice. With the entry kept, the new leader finds the cancel and answers it with the refusal already in the WAL, as it does for
any other command.

The entry also keeps the rule that a member may not use a `ClOrdID` twice in a day (R-0119) true for the refused cancel's own
`ClOrdID`.

## 4. How it works

### 4.1 The matching engine says that the order is still open

The engine sends each report to the sequencer inside a `WalRecord`. `WalRecord` gets a new field, `order_takes_another_cancel`, which
the engine sets to true on a report that refuses a cancel for the first or the second reason of section 1. The engine sets it because
only the engine knows. The sequencer does not work it out from the report's other fields.

The engine also fills in two things the sequencer needs to find the entries: the `OrigClOrdID` of the cancel, in the existing field
`orig_cl_ord_id`, and the protocol of the session, in a new field, `session_protocol`. The existing `origin_gateway_id` does not
serve, because the sequencer writes it into a report's record only when the member is connected at the time.

### 4.2 The leading sequencer decides

Before it writes the report into the WAL, the leading sequencer sets `order_takes_another_cancel` to false if the member's firm has
used its whole share of the table. Otherwise it leaves the field as the engine set it. If the field is true in the record written,
the firm's count of new orders goes up by one.

### 4.3 Every sequencer does what the record says

When a record with the field set to true is added to the WAL, or read while the table is rebuilt, the sequencer:

1. finds the refused cancel's entry, from its comp id, protocol and `ClOrdID`;
2. if that entry is already marked as refused, does nothing more;
3. marks it as refused, and removes the mark from the order's entry.

Step 2 is needed because an engine may report the same refusal twice, the second time marked as a possible repeat, after an engine
restarts or another takes the lead. By then the member may have sent its second cancel, and the order may be marked again because of
it. Without step 2, the repeated report would remove that mark too.

The mark on a cancel's entry is the same bit of the entry that says, on an order's entry, that the order has a cancel. A cancel's
entry does not use that bit today, so an entry does not grow.

`FirmShares` counts these records wherever it counts new orders, from the WAL, so the count survives a restart or a change of leader.
A repeated report that is counted twice uses up slightly more of the share than it should. It can never let the table fill.

### 4.4 If the follower's WAL is cut back

A follower whose WAL differs from the leader's cuts it back to where the two agree. Its table may then have freed an order because of
a refusal its WAL no longer holds. This is harmless. The cancel that was refused is either in the WAL or not. If it is, the engine
reads it before any later cancel and refuses it again, and the later one is carried out. If it is not, the later one is the order's
first cancel.

## 5. What the member sees

- It is told that its cancel was refused, why, and that its order is still open. It sends another, with a new `ClOrdID`, and that one
  is carried out. It may be refused, and try again, more than once.
- A second cancel sent **before** the answer to the first has come back may still be refused with "a cancel for this order was already
  received", which is then true.
- A firm that has used its whole share of new orders for the day cannot have a wrong cancel forgiven: the next cancel for that order
  is refused as it is today. A cancel that is right the first time is always carried out. The shares are set far above what a firm is
  expected to send, and an operator is warned at 75% and at 90% of one.

## 6. What it costs

- **An order, and a cancel that is carried out:** one comparison for each report the sequencer writes, of a field it has already
  decoded.
- **A refused cancel:** two look-ups in the table.
- **Memory:** none.

## 7. How it will be shown to work

Each test is made to fail on purpose before it is believed.

- **Unit tests of the table:** an order is freed by a refusal and takes another cancel; the refused cancel is still found; a repeated
  refusal does not free the order a second time.
- **The rebuilt table is the same as the one kept.** A test writes a long random sequence of orders, cancels, refusals and repeated
  refusals, and compares the table the leader kept with the one rebuilt from the same WAL.
- **Scenario 147**, through the FIX gateway, and **scenario 57**, through the binary gateway: a cancel with the wrong `Symbol`, one with
  the wrong `Side`, then a correct one, which cancels the order. Scenario 147 fails today, at the second of these.
- **A change of leader between the refusal and the second cancel:** a new scenario. The second cancel is carried out by the new leader,
  and the refused cancel, sent again, is answered and is in the WAL once. With the refused cancel's entry removed instead of kept, it
  must fail.
- **A restart of both sequencers between the refusal and the second cancel:** the same checks.
- **A firm at its share:** wrong cancels use it up, after which an order is no longer freed. With the refusals not counted, it must fail.
- Scenario 139, which sends a second cancel while the first is under way, passes unchanged, as do the loop and both full
  high-availability suites.

## 8. Decisions to be made

1. **A refused cancel that frees its order counts as one new order against the firm's share.** Recommended. Without a count, a member
   could fill the table by sending wrong cancels without end, and bring about a halt of trading. A fixed number of refusals for each
   order was considered; the table would have to be made larger to hold that number for every order of the day, for something that
   few orders ever need.
2. **A cancel that was voided because applying it killed an engine does not free its order.** Recommended. Another cancel for the same
   order is likely to reach the same defect and kill the engines again. The supervisor restarts an engine once and gives up at the
   second interruption, so one member trying again could stop trading for everyone.
   That member's order stays open, with no way for the member to cancel it except by disconnecting, if it asked for that.
