# Another cancel after the matching engine refuses one {#another_cancel_after_a_refusal}

**Status: built.** This is the design for letting a member cancel an order when its earlier request to cancel that order was
refused and the order is still open. Section 8 gives the two decisions it rests on, both agreed with Andrew on 13 December 2026.

## 1. The problem

The matching engine refuses a request to cancel whose `Symbol` or `Side` is not the order's, and leaves the order open (R-0236). The
member corrects the mistake and sends another request. If the sequencer took only one cancel for each order, it would refuse that one,
with the text "a cancel for this order was already received", and every later one too. The order could still trade, and the member would
have no way to cancel it for the rest of the trading day, except by disconnecting if it asked for its orders to be cancelled when it
disconnects.

The sequencer's rule of one cancel for each order is in section 3.2 of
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

### 4.1 How the sequencer knows that the order is still open

The matching engine's report of a refused cancel gives the order's own status, as the book holds it (R-0151): New, with the order's
`OrderID`, while the order is open, and Rejected when the engine holds no such order. Every refusal of a cancel fills in these fields in
one place, `MatchingEngineStateMachine::describe_order_named`. So a rejected report that names the order to be cancelled, in
`OrigClOrdID`, and gives its status as New is a refusal that left the order open. The engine sends nothing more than that.

The third reason of section 1 gives such a report too. The sequencer wrote the void itself, so it knows which cancels were voided.

### 4.2 The leading sequencer decides

The leading sequencer decides as it writes the report into the WAL (`SequencerThread::order_takes_another_cancel_after`). The order may
be sent another cancel if the refusal left it open, the cancel was not voided, the member's firm has not used its whole share of the
table, the table is not so nearly full that trading has been halted for it, and no record before this one has already freed the order
because of the same refusal. If so, the leader sets the field
`order_takes_another_cancel` of the `WalRecord` it writes to true, and counts one new order against the firm.

The record also has to say which entries are meant. The `ClOrdID` of the refused cancel and the member's comp id are in it already. The
leader adds the order's `ClOrdID`, in `orig_cl_ord_id`, and the protocol of the session, in `session_protocol`. The existing field
`origin_gateway_id` does not serve, because the sequencer writes it into a report's record only when the member is connected at the
time.

### 4.3 Every sequencer does what the record says

When a record with the field set to true is added to the WAL, or read while the table is rebuilt, the sequencer:

1. finds the refused cancel's entry, from its comp id, protocol and `ClOrdID`;
2. if that entry is already marked as refused, does nothing more;
3. marks it as refused, and removes the mark from the order's entry.

Step 2 is needed because the WAL may hold the same refusal twice. A new leader writes again the reports it kept while it followed, in
case the old leader had not sent them, and an engine repeats its reports after it restarts. The leader looks for the mark of step 3
before it writes the second (section 4.2), but cannot see it in the short time after it starts, while its table is being built. By then the member may have sent its second cancel, and the order may be marked again because of
it. Without step 2, the repeated report would remove that mark too.

An entry is a position in the WAL, and two bits of it are not needed for the position. One says whether the entry is a cancel's. The
other is the mark: on an order's entry it says that the order has a cancel, and on a cancel's entry that its refusal has freed the
order. So an entry does not grow. Knowing which entries are cancels' also keeps a cancel that names another cancel, instead of an
order, from taking an entry ([BUG-0338](../bug_list.md#bug_0338)).

`FirmShares` counts these records wherever it counts new orders, from the WAL, so the count survives a restart or a change of leader.
A refusal repeated while the leader's table is being built may be counted twice, which uses up slightly more of the share than it
should. It can never let the table fill.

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
  is refused. A cancel that is right the first time is always carried out. The shares are set far above what a firm is
  expected to send, and an operator is warned at 75% and at 90% of one.

## 6. What it costs

- **An order, and a cancel that is carried out:** one comparison for each report the sequencer writes, of a field it has already
  decoded, and 2 bytes more in each record of the WAL.
- **A refused cancel:** two look-ups in the table.
- **Memory:** none.

## 7. How it is shown to work

Each test was made to fail on purpose before it was believed.

- **Unit tests of the table** (`LoggedCommandIdentifiersTest`): an order is freed by a refusal and takes another cancel; the refused
  cancel is still found; a repeated refusal does not free the order a second time.
- **Every copy of the table agrees** (`ReplicatedWalTest`). A test writes a random run of orders, cancels, refusals and repeated refusals,
  and compares the leader's table, the follower's, and one built again from the WAL with what the rule says they should hold.
- **Scenario 147**, through the FIX gateway: a cancel with the wrong `Symbol`, one with the wrong `Side`, then a correct one, which
  cancels the order. **Scenario 57** checks the refusal through the binary gateway.
- **Scenario 148.** One order's cancel is refused, and another's is refused twice. The leading sequencer is killed and started again, so
  that it builds its table again from the WAL. The new leader carries out the corrected cancel of the first order, and still refuses the
  refused cancel's `ClOrdID` as used. The new leader is then killed, and the first sequencer carries out the corrected cancel of the
  second order. The firm then uses up its share
  with orders and refused cancels together, after which an order whose cancel is refused takes no other, and an order not yet sent a
  cancel takes one.
- **Scenario 149.** Both matching engines are made to die applying a cancel. The cancel is voided and refused, its order stays open, and
  another cancel for that order is refused by the sequencer, while a cancel of another order is carried out.
- **Scenario 139**, which sends a second cancel while the first is under way, passes unchanged.

## 8. Decisions made, 13 December 2026

1. **A refused cancel that frees its order counts as one new order against the firm's share.** Without a count, a member
   could fill the table by sending wrong cancels without end, and bring about a halt of trading. A fixed number of refusals for each
   order was considered; the table would have to be made larger to hold that number for every order of the day, for something that
   few orders ever need.
2. **A cancel that was voided because applying it killed an engine does not free its order.** Another cancel for the same
   order is likely to reach the same defect and kill the engines again. The supervisor restarts an engine once and gives up at the
   second interruption, so one member trying again could stop trading for everyone.
   That member's order stays open, with no way for the member to cancel it except by disconnecting, if it asked for that.
