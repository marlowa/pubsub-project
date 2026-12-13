# The record of commands never stops trading {#the_record_of_commands_never_stops_trading}

**Status: agreed by Andrew, 28 November 2026, and built.** The design for
[BUG-0293](../bug_list.md#bug_0293). The decisions in section 8 were made by Andrew on 28 November 2026.

## 1. The problem

Before the leading sequencer gives a command its number, it makes sure the same command is not already in the WAL, so
that nothing is ever sequenced twice ([one_check_against_sequencing_twice.md](one_check_against_sequencing_twice.md)).
It does that quickly with the record of command identifiers, `LoggedCommandIdentifiers`: a table in memory holding,
for each command it records, a number made from the command's identity (its comp id and `ClOrdID`) and where in the
WAL the command is. A number not in the table proves the command is not in the WAL, so nothing needs to be read.

The table has a fixed size, reserved and locked into memory when the sequencer starts. Once it is full, a number not
in it proves nothing, because the command may have been written after the table filled. The only other way to settle
the question is to search the WAL itself, backwards from its end, and late in a trading day that takes tens of
seconds for each command, on the thread that sequences orders.

Measured on 28 November 2026, with a table that took an entry for every new order and every cancel: the trading-day
latency run sends about 24.5 million commands, and a table of 20 million filled 82 minutes into its sustained phase.
The search then held each leading sequencer's thread for about 44 seconds, its lease ran out, the lead passed between
the two sequencers every few seconds, and the venue answered no order for the rest of the run. A limit being reached
must not stop the venue, so the table has to be sized by something no member can drive without bound, and a full
table must never fall back on the search.

## 2. What this design changes, in brief

1. **The table is sized by new orders, not by commands.** It holds an entry for each new order and one for that
   order's first cancel. A further cancel for an order that already has one is refused at once and never sequenced, unless
   the first was refused and left the order open, when each counts as one new order of the firm's. A
   cancel for an order the venue does not know is sequenced without an entry. So no number of cancels can fill the
   table, and its size is the number of new orders the venue takes in a day.
2. **Each firm has a share of the table**: the most new orders it may place in a day. When a firm reaches its share,
   that firm's new orders are refused, from every one of its comp ids, its cancels are still carried out, and an
   operator is told. Every other firm trades on. The shares add up to no more than the table holds, and the sequencer
   checks that when it starts, so **no member, and no group of members, can fill the table or bring about a halt.**
3. **An operator is warned as each firm nears its share, and as the table as a whole fills**, at 75% and again at 90%.
4. **The venue halts trading by itself only as a last defence** against a share set wrongly or a fault, at the point
   where the room left would just hold one cancel for every order that can be resting at once. New orders are refused;
   cancels, phase changes and the end of day go on. That halt cannot be lifted until the next trading day. With the
   shares checked at start, members' orders cannot reach it.
5. **The search of the whole WAL for a full table is removed.** If the table fills anyway, the command is refused,
   never searched for.

## 3. What the table holds

### 3.1 New orders

Each new order takes one entry, keyed by the number made from its comp id and `ClOrdID`, holding where in the WAL the
order is, as every entry does now. A new order whose number is already in the table is checked by reading the one WAL
record at that position, as now: if it is the same order sent again by its gateway, it is answered with what became of
the original; if it is a member using an identifier again, it is refused.

That includes a new order using the identifier of an earlier **cancel** from the same member, because the cancel has an
entry of its own (section 3.2). FIX requires every request's `ClOrdID` to be unique for the day, and a new order
sharing a cancel's identifier would leave two different messages under one identifier in that member's reports.

### 3.2 Cancels

A cancel names the order it cancels, by `OrigClOrdID`. The sequencer looks that order up in the table:

- **The order has an entry, and no cancel yet.** The cancel takes an entry of its own, keyed by the number made from
  its own comp id and `ClOrdID`, and the order's entry is marked as having a cancel. So a cancel sent again by its
  gateway after a change of leader is found by its own number and answered with what became of the original, as now.
- **The order already has a cancel**, which has not been refused. An order can be cancelled only once, so a second cancel cannot do
  anything. (After the matching engine refuses a cancel and the order stays open, the order may be sent another:
  [another_cancel_after_a_refusal.md](another_cancel_after_a_refusal.md).) The second cancel
  is refused at once and never sequenced or written to the WAL, with the reason `CancelAlreadyReceived`. The member is
  answered as every refusal by the sequencer is answered: a session-level `Reject` (35=3) with `SessionRejectReason`
  99, Other, from the FIX gateway, and a `RequestRefused` with the same reason from the binary gateway, each with the
  text "a cancel for this order was already received". It is not an order cancel reject, because that must state the
  order's current status, which only the matching engine holds ([gateway_refusals.md](../venue/gateway_refusals.md)).
- **The order has no entry**, or what the cancel names is another cancel. The venue holds no such order today. The cancel is sequenced as now, without an entry,
  and the matching engine rejects it as naming an unknown order. Repeating it changes nothing.

A second cancel that is the **first cancel sent again** after a change of leader carries the same `ClOrdID` as the
first, so it is found by its own number in the first case above and never reaches the second.

### 3.3 What the venue writes for itself

Commands the venue makes itself, such as the cancel of a member's resting orders when its grace period runs out and the
technical events of the trading phases, do not carry a member's comp id and `ClOrdID`, are not checked, and take no
entry, as now.

## 4. The size, and what it costs

The setting becomes the most new orders the venue takes in a day, each cancelled once. The table holds twice that many
entries, one for each order and one for its cancel. Each entry is 24 bytes; the table is a power of two of entries,
never more than 90% full, and is locked into memory in each of the two sequencers.

| Most new orders in a day | Entries | Memory in each sequencer |
|---|---|---|
| 30 million, development | 60 million | 1.5 GiB |
| 100 million | 200 million | 6 GiB |
| 200 million, a MiFID test | 400 million | 12 GiB |
| 400 million, a MiFID test doubled | 800 million | 24 GiB |

The environments that stand for production set 200 million today, as a number of commands; under this design that
figure becomes a number of new orders, and their table doubles from 6 GiB to 12 GiB. Each process's limit on locked
memory must cover it ([locked_memory_requirement.md](../operations/locked_memory_requirement.md)); the sequencer
already checks that before it is ready and refuses to start if it does not.

**This setting is the venue's daily capacity for new orders.** Its comment in each environment file, and the
operations documents, say so before anything else about it.

## 5. Each firm's share

A halt is what someone attacking the venue would want: it stops trading for everyone and is news. So no member may be
able to bring it about, whether alone, through many comp ids, or with other members.

**The share.** Each firm, the entity a member's comp ids belong to (`pubsub_firm`, to which every comp id belongs
through `pubsub_comp_id.firm_id`), has a figure: the most new orders its comp ids together may place in one trading
day. It is a new column of `pubsub_firm`, `most_new_orders_in_a_day`, with a default for every firm that has none of
its own, and a larger figure set for a firm known to be busy. A firm's comp ids share it, so a firm gains nothing by
using many comp ids.

**When a firm reaches its share**, the leading sequencer refuses each further new order from any of that firm's comp
ids, without sequencing it. The member is sent a rejection with `OrdRejReason` 3, "Order exceeds limit", and the text
"the firm's limit on new orders for the day is reached". Its cancels are still checked, sequenced and carried out, so
that it can take its orders off the book. The sequencer logs once, at Critical, which reaches syslog, that the firm has
reached its share, and sends a test event. Every other firm trades on.

**The shares fit the table, with room to spare.** The shares of all enabled firms, each at its own figure or the
default, add up to no more than 90% of the table's new orders less the open-order capacity kept for cancels (section
6). The other 10% is left unallocated, so that a share can be raised during the day (section 5.1). The leading sequencer
checks this when it starts and refuses to start, at Critical, naming the total and the table's size, if they do not
fit; and it checks the shares again before writing them at the start of the day. With that true, every firm can place every order of its share and cancel every one, and the table still has room:
nothing members do can fill it.

**What the sequencer is given, and when a share takes effect.** At start it reads, from the same export of the
database the authentication service reads, each enabled comp id's firm and each enabled firm's share, or the default,
`[commands] default_firm_new_orders_in_a_day`, for a firm with no figure of its own. When it writes the start of the
trading day, the leading sequencer also writes the shares in force for the day into the WAL, as it writes the day's
trading schedule. **An edit to a firm's share in the database takes effect from the next trading day**; a change for
the current day is made by an operator's request to the leading sequencer and is itself written into the WAL (section
5.1). A sequencer that starts or takes the lead during the day uses the shares the WAL holds for the day, the start of
day's and any changed since, not the export, so the two sequencers always apply the same shares and a restart cannot
bring in an edit that was meant for the next day. It counts each
firm's new orders as it rebuilds the table from the WAL, so a firm's count survives a restart or a change of leader.

### 5.1 Changing a share

A share may be set wrongly, or a firm may have a good reason to need more or less on a given day, so a share can be
changed in two ways.

- **For the next trading day onward**, on the firm's page of the administration service, where a firm's other details
  are edited now (`FirmHandler`). Only an administrator signed in as `ADMIN` can save a change; a `VIEWER` can only
  look. The figure in the database changes, and the export the sequencer reads at its next start carries it.
- **For the current trading day**, by an operator's request to the leading sequencer, sent over the operator connection
  as a halt or a phase request is sent now, which needs the operator's certificate. The firm's page offers to send this
  request as well, after saving, for a change that should apply today too. The leading sequencer checks the request and,
  if it accepts it, writes the firm's new share into the WAL as a record of its own; it applies from that record on, in
  both sequencers and in any sequencer that starts later in the day.

**A change for today is checked.** It is refused, with the reason, if the shares would then add up to more than the
table allows, the 90% of section 5. A share lowered below what the firm has already placed is accepted: the firm's
further new orders are refused from then on, and it can still cancel.

**Every change is recorded**, with who made it, when, the firm's old and new share, and the reason given, which the
page and the request both require. A change for today is in its WAL record, the permanent record of the day, and in the
leading sequencer's Quill log at Warning. An edit on the administration service's pages is recorded in a new table of
the database, `pubsub_firm_share_change`, written in the same transaction as the edit.

**Warnings.**

- **For each firm**, one line at Warning when it has placed 75% of its share, and one at Critical at 90%.
- **For the table as a whole**, one line at Warning at 75% of its entries and one at Critical at 90%, each naming the
  five firms with the most new orders and how many each has. With the shares fitting the table these should never
  appear; if one does, a share or the table is set wrongly.

A gauge, `sequencer_command_record_entries`, shows the table's entries against its size, and a test event is sent
beside each line.

**Beside the per-second limits.** Each comp id's new orders and cancels per second are limited as now, as the London
Stock Exchange and CME limit theirs. Neither publishes a limit on a member's orders over a day; the firm's share is this
venue's own, needed because of what the table guards against.

## 6. The halt, as a last defence

The shares keep members' orders from reaching this point (section 5). It is kept for a share or a table size set
wrongly, or a fault. When the entries left in the table fall to the matching engine's open-order capacity, the most orders that can be
resting at once, the leading sequencer writes a `TechnicalEvent` halting trading, with a new reason,
`CommandRecordNearlyFull`, and logs it at Critical. At that point every order that can still be resting has room for
its one cancel.

Everything else is what a halt already does ([trading_phases.md](../venue/trading_phases.md)):

- The gateways refuse new orders, telling the member the venue is halted, with `OrdRejReason` Exchange closed.
- Cancels are passed on and carried out.
- Phase changes, the close and the end of day go on as usual.

**The halt cannot be lifted until the next trading day.** A request to lift it is refused, as a lift is now refused
when no matching engine leads (`TradingHaltState::may_lift`), with the reason that the record of commands is nearly
full and lifting the halt would fill it. Every trading day starts with an empty table.

A sequencer that starts during the day rebuilds the table from the WAL, as now, and reads the halt from the WAL, as it
reads any halt. The refusal to lift it depends only on how full the table is, so it holds after a restart or a change
of leader too.

The open-order capacity is the matching engine's `order_book_region_capacity`, set in each environment file; the
sequencer is given the same figure when it is deployed.

## 7. If the table fills anyway

The halt is written before the table can fill, and after it only cancels of known orders take entries, at most one
each. If it fills all the same, through a fault or a figure set wrongly, the sequencer never searches the whole WAL.
A command whose number is not in a full table is refused, with the reason that the record of commands is full, logged
once at Critical. The search of the WAL for commands a full table cannot settle is removed from
`ReplicatedWal::find_command`. The search stays for the two cases it is needed for besides: while the table is still
being built, in the second or so after the sequencer starts, and when the record at an entry's position is not the
command looked for.

## 8. Decisions made, 28 November 2026

1. **The venue does not shut down when the table is full; it stops taking new orders and the trading day continues
   with its ordinary phase changes to the end of day.** (Andrew, in place of a shutdown.)
2. **The table holds new orders, and each order's first cancel**, so that it is sized by orders and cancels cannot be
   used to fill it.
3. **A new order using the identifier of an earlier cancel is caught**, which is why each first cancel has an entry of
   its own; a further cancel for the same order is refused without being sequenced. The cost is about twice the memory
   of a table holding new orders alone.
4. **Trading halts when the room left equals the matching engine's open-order capacity, and that halt cannot be lifted
   until the next trading day.**
5. **Each firm has a share of the table, its most new orders in a day**, held in the database with the firm; a firm
   that reaches it has its new orders refused and its cancels carried out, and the shares must fit the table, checked
   when the sequencer starts. A share for each comp id would let a firm with many comp ids fill the table, and a halt is
   exactly what someone attacking the venue would want. (Andrew; no other exchange is known to publish such a limit.)
   The per-second limits for each comp id stay.
6. **The setting is renamed `[commands] most_new_orders_in_a_day`**, and its comment in every environment file says
   first that it is the venue's daily capacity for new orders.
7. **The two warning points, 75% and 90%, are fixed in the code**, since nothing yet calls for them to differ.


8. **A firm with no share of its own has the default**, `[commands] default_firm_new_orders_in_a_day`, set in each
   environment file.
9. **An edit to a firm's share in the database takes effect from the next trading day.** The shares in force are
   written into the WAL at the start of the day, and a sequencer that starts or takes the lead during the day uses
   those and any changed since.
10. **A share can be changed for the current day** by an operator's request to the leading sequencer, written into the
    WAL, so that a share set wrongly can be corrected and a firm with good reason can be given more or less.
11. **A change for today is refused if the shares would no longer fit the table**; a share lowered below what the firm
    has already placed is accepted, and the firm's further new orders are refused.
12. **The shares add up to no more than 90% of the table**, leaving 10% unallocated as room for raises during the day.
13. **Every change of share is recorded** with who made it, when, the old and new figures and the reason: in the WAL
    for a change for today, and in a new database table for an edit on the administration service's pages.
14. **A second cancel is answered as every refusal by the sequencer is**: a session-level `Reject` from the FIX gateway
    and a `RequestRefused` from the binary gateway, with the text "a cancel for this order was already received", not
    an order cancel reject, which must state the order's status that only the matching engine holds.

## 9. How it is shown to work

Each scenario runs with the table set small in its own configuration, so that it fills in seconds.

- **A firm's share.** Two firms, one with two comp ids, each given a small share. The firm with two comp ids sends from
  both until the warnings at 75% and 90% and the refusal are written; after it, each of its comp ids has its new orders
  refused with `OrdRejReason` 3 and its cancels carried out, while the other firm's new orders are accepted throughout.
  With the share counted for each comp id instead of each firm, it must fail.
- **Shares that do not fit.** The sequencer is started with shares adding up to more than the table and refuses to
  start, with status 1.
- **A share changed for today.** An operator raises a firm's share during the day after it has been refused; its new
  orders are accepted again, the change is in the WAL with who, when, the old and new share and the reason, and after
  the leading sequencer is restarted the raised share still applies. A raise that would make the shares exceed 90% of
  the table is refused with its reason. With the change not written into the WAL, the restart must bring back the old
  share and the scenario must fail.
- **An edited share waits for the next day.** A firm's share is edited in the database during the day and the leading
  sequencer is restarted; the firm is still held to the share written at the start of the day. With the shares taken
  from the export on a restart, it must fail.
- **The halt.** With the shares switched off, new orders are sent until the warnings at 75% and 90% and the halt are
  written; the test events show
  each, and the Quill log is not read. After the halt, a new order is refused with Exchange closed, a cancel of a
  resting order is carried out, a request to lift the halt is refused, and the end of day is written. With the halt
  taken out, the same scenario must fail.
- **A second cancel.** A member sends two cancels, with different `ClOrdID`s, for one order. The second is refused with
  a session-level `Reject` carrying the text "a cancel for this order was already received", and is not in the WAL.
  With the check taken out, it must fail.
- **A cancel's identifier used again.** A member cancels an order and then sends a new order using the cancel's
  `ClOrdID`. It is refused as an identifier already used. With cancels given no entry of their own, it must fail.
- **Cancels cannot fill it.** A member sends many cancels for orders that do not exist; the count of entries does not
  change.
- **A full table refuses, never searches.** A unit test fills a table with the halt switched off and checks that a
  further command is refused at once, with no read of the WAL.
- The scenarios that check commands sent again and identifiers used again pass unchanged: 67, 71, 74 and 99 (a command
  sent again is sequenced once, and answered from the WAL), 96 and 97 (an identifier used again), and 22, 23 and 40
  (resends).

The trading-day latency run of `profiles/trading_day_latency.toml` then runs to its end, which it does not today.

## 10. The order of building

1. The table keyed as in section 3: an entry for each new order and each first cancel, and the order's entry marked
   when it has a cancel; a second cancel refused at the sequencer, with the gateways' rejections for it. Unit tests.
2. The search for a full table removed, and a full table refusing (section 7).
3. The firm's share: its column in the database, its export, the sequencer reading it at start and checking the
   shares fit, and writing the day's shares into the WAL at the start of the day; the operator's request to change a
   share for the day, its WAL record and its checks; the field on the firm's page, with the reason it requires, and
   the table recording each edit; the count for each firm, rebuilt from the WAL; the refusal, the gateways' rejections for it, the
   warnings, the gauge and their test events (section 5).
4. The halt, its new reason, and the refusal to lift it (section 6); the open-order capacity given to the sequencer.
5. The setting renamed and its comments rewritten in every environment file; `perf_run.py`'s check of a profile
   against it changed to count new orders.
6. The scenarios of section 10, then both full suites and the trading-day latency run.
