# The venue

The deployable components. Each is a process you can start, with its own configuration and its own place in
the order flow. The clickable [architecture map](../orientation/architecture.md) is the fastest way in.

- [fix_order_gateway.md](fix_order_gateway.md) — The FIX session layer: logon, sequence numbers, execution reports
- [binary_order_gateway.md](binary_order_gateway.md) — The binary protocol gateway
- [gateway_throttles.md](gateway_throttles.md) — Per-session limits on placing and cancelling, configured per comp id. The amend limit is provisioned too, but neither gateway supports amends yet
- [matching_engine.md](matching_engine.md) — The book of open orders, which survives the process; the standby applies the same commands from the WAL; leadership and catch-up. It does not match orders
- [the_engine_holds_its_memory_from_the_start.md](the_engine_holds_its_memory_from_the_start.md) — The engine supplies and locks its order map's memory before it is ready, so that a shortage stops it at the start of the day instead of killing it during it. Built for BUG-0028
- [the_sequencer_holds_its_memory_from_the_start.md](the_sequencer_holds_its_memory_from_the_start.md) — What the sequencer reserves, the growth measured during a day that it does not explain, and how it is to hold its memory from the start as the engine does. **Proposed for BUG-0131 and BUG-0121**
- [sequencer.md](sequencer.md) — The sequencing design: ordering, the WAL commit, and fanout
- [sequencer_app.md](sequencer_app.md) — The sequencer as a deployed component
- [dividing_the_sequencer_and_matching_engine.md](dividing_the_sequencer_and_matching_engine.md) — The design for dividing the sequencer and the matching engine into parts, each with one job and its own state (built)
- [arbiter.md](arbiter.md) — The third party that settles leadership when the peers cannot
- [order_activity_recorder.md](order_activity_recorder.md) — The order activity recorder: what it publishes outside the venue, where it starts, which of the pair publishes, and how it ends the day
- [witness.md](witness.md) — The quorum witness
- [drop_copy.md](drop_copy.md) — The drop copy gateway: a read-only FIX session that receives a copy of the execution reports and cancel refusals for a firm's comp ids
- [messages_that_cannot_be_decoded.md](messages_that_cannot_be_decoded.md) — Every place a component reads a message it did not produce, and what it does when the message cannot be decoded, is too large, or makes its handler throw
- [authentication_service.md](authentication_service.md) — Credential checking for member logons
- [admin_service.md](admin_service.md) — The Java administration service
- [fix_test_client.md](fix_test_client.md) — The web client used to drive the venue by hand or by script, through either gateway
- [trading_phases.md](trading_phases.md) — What the venue is doing, how it says so, and why a halt cannot leave the process that declares it
- [trading_day_and_reference_data.md](trading_day_and_reference_data.md) — Exploratory design for starting a trading day: the trading date, moving from one phase to the next, replay, and the requirement any reference data must meet
- [trading_day_plan.md](trading_day_plan.md) — Design plan for the whole trading day: every phase, how the venue moves between them, what members and components are told, and the order of work
- [start_and_end_of_day.md](start_and_end_of_day.md) — Every file the venue writes during a trading day, and the procedures that start a day and end one
- [long_orders.md](long_orders.md) — Orders that outlive the trading day: out of scope under principle V2, and how they would be built if brought into scope
- [gateway_refusals.md](gateway_refusals.md) — how a gateway answers a request to cancel that it refuses itself: a session-level Reject in FIX and `RequestRefused` in the binary protocol, as Euronext does, and why the gateways keep no list of open orders
- [sequencer_order_path_without_the_heap.md](sequencer_order_path_without_the_heap.md) — the design for BUG-0131: the leading sequencer's map of which session placed each order, and its reports waiting for a commit, without heap allocation or copying (designed, not built)

---

Back to the [documentation contents](../README.md).
