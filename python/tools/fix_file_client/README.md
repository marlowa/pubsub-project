# FIX file client

`fix_file_client.py` sends FIXT.1.1 messages from a text file to a FIX gateway. It manages the TCP session, assigns message sequence numbers, calculates BodyLength and CheckSum, and tracks replies to application requests.

The client uses plain TCP; it has no TLS option. Logon tag `554` therefore carries the password unencrypted on the connection. Use it only on a trusted local or private network, and do not send real credentials over an untrusted connection.

## Quick start

From this directory, connect to the development gateway on port `9881`, provide the security ID required by the example, and place and cancel 1,000 orders:

```sh
python3 fix_file_client.py \
  --host localhost \
  --port 9881 \
  --retry-logon-sequence \
  --define securityId=1234 \
  --report-execution-reports \
  examples/place_cancel-1000.fix
```

`--retry-logon-sequence` is useful when the gateway remembers sequence numbers from an earlier connection. It retries recognized Logon sequence rejections and adopts the inbound sequence on the successful Logon response. A sequence-retry warning followed by “Logon sequence recovery succeeded” is not itself a failed run.

The development examples use the password `stubpassword`. In `examples/place_cancel-oneMillion.fix`, SenderCompID is supplied with `-D compid=...`, so separate client instances can use different IDs. For example, pass `-D compid=APM002` to use `APM002`. The other examples currently have `APM001` in their FIX fields. `securityId=1234` is an example value; use a SecurityID accepted by your venue.

## Example FIX file

This small file logs on, places a limit order, cancels it, and logs out. Save it as `place_cancel.fix`:

```text
# Logon
8=FIXT.1.1|9=0000|35=A|34=${seqNum()}|52=${now()}|49=${value(sender)}|56=${value(target)}|98=0|108=60|789=${inboundSeqNum()}|554=${value(password)}|1137=9|10=000|

# Place and cancel one order
repeat=1
orderid=${uid()}
cancelid=${uid()}
8=FIXT.1.1|9=0000|35=D|34=${seqNum()}|52=${now()}|49=${value(sender)}|56=${value(target)}|11=${value(orderid)}|55=${value(symbol)}|48=${value(securityId)}|22=8|54=1|60=${now()}|38=10|40=2|44=100.00|10=000|
8=FIXT.1.1|9=0000|35=F|34=${seqNum()}|52=${now()}|49=${value(sender)}|56=${value(target)}|41=${value(orderid)}|11=${value(cancelid)}|55=${value(symbol)}|54=1|60=${now()}|10=000|
endrepeat

# Logout
8=FIXT.1.1|9=0000|35=5|34=${seqNum()}|52=${now()}|49=${value(sender)}|56=${value(target)}|10=000|
```

Run it with:

```sh
python3 fix_file_client.py \
  --host localhost --port 9881 --retry-logon-sequence \
  -D sender=APM001 -D target=GATEWAY -D password=stubpassword \
  -D symbol=AAPL -D securityId=1234 \
  place_cancel.fix
```

The repository examples are:

- `examples/place_cancel-1000.fix`: 1,000 place/cancel cycles. With no outstanding requests, a clean run should finish green.
- `examples/new_orders_with_groups.fix`: a number of new orders, each with repeating groups, given with `-D count=N`, and the password with `-D password=...`. `scripts/perf_run.py` and `scripts/callgrind_run.py` run one client with this file for each session of their FIX load.
- `examples/place_amend_cancel.fix` and `examples/place_amend_cancel-1000.fix`: place, send an amend, and cancel the original order. The current venue ignores `35=G` (OrderCancelReplaceRequest), so the amend remains pending and the client reports it after the response-drain timeout. A red result for this example is expected until the venue supports amendments.

Each request needs its own `ClOrdID(11)`. The examples use separate `orderid`, `amendid`, and `cancelid` values. The cancel's `OrigClOrdID(41)` identifies the order version it cancels.

## FIX file format

- Put one complete FIX message on each nonblank, noncomment line. Lines beginning with `#` and blank lines are ignored.
- Separate fields with `|`; the client converts these to FIX SOH delimiters (`0x01`).
- Include tags `8`, `35`, `34`, `49`, and `56`. The client replaces `34` with its current outbound sequence number. It recalculates `9` (BodyLength) and `10` (CheckSum); supplied values for those tags are discarded.
- Tags must be numeric and fields ASCII. Do not put `|`, SOH, or line breaks inside values.
- The first executable message must be Logon (`35=A`). An explicit Logout (`35=5`) may be the final message.
- Input paths may be absolute or relative to the current working directory.

### Repeat blocks and named values

A block repeats its messages and assignments once per iteration:

```text
repeat=3
orderid=${uid()}
cancelid=${uid()}
... FIX messages referring to ${value(orderid)} and ${value(cancelid)} ...
endrepeat
```

Assignments are allowed only inside a repeat block, and the supported assignment expression is `${uid()}`. Assigned values are local to one iteration, so each iteration gets fresh IDs. Repeat blocks cannot be nested. Only application message types `D`, `F`, and `G` may appear in a block; Logon and Logout stay outside it. A one-line form is also accepted: `repeat=3 8=FIXT.1.1|...`.

The repeat count, in either form, is a positive whole number or `${value(name)}`. With `${value(name)}` the count comes from a `-D name=N` option on the command line, so one file can be run with any count: `repeat=${value(count)}` with `-D count=1000000` runs a million iterations. No other function is accepted as a count.

Function expressions are case-sensitive:

| Expression | Meaning |
|---|---|
| `${now()}` | Current UTC timestamp with nanosecond fractional precision. |
| `${seqNum()}` | Current outbound MsgSeqNum. `${seqnum()}` is also accepted. |
| `${inboundSeqNum()}` | Current next expected gateway sequence; commonly used for Logon tag `789`. |
| `${uid()}` | A new 16-character hexadecimal identifier. |
| `${uid(name)}` | A new identifier saved under `name` for later `${value(name)}` references. |
| `${value(name)}` | A value supplied with `-D` / `--define` or assigned in the current repeat iteration. |

A value name starts with a letter and may then contain letters, digits, or underscores. Define each name once. Values must be nonempty ASCII and cannot contain `=`, `|`, SOH, or line breaks.

## Command-line options

The input file is positional. `--host` and `--port` are required. Defaults below apply to optional arguments.

| Option | Default | Description |
|---|---:|---|
| `-h`, `--help` | — | Show usage and exit. |
| `file_name` | required | Input FIX file. Relative paths start from the current working directory. |
| `--host HOST` | required | Gateway host name or IP address. |
| `--port PORT` | required | Gateway TCP port; must be a positive integer. |
| `-D NAME=VALUE`, `--define NAME=VALUE` | none | Define a value available through `${value(name)}`. Repeat for multiple values; duplicate names are an error. |
| `--outbound-sequence-number N` | `1` | Starting client MsgSeqNum; must be positive. Sequence retry may replace it with the number requested by a recognized gateway rejection. |
| `--inbound-sequence-number N` | `1` | Initial next expected gateway MsgSeqNum; must be positive. Used for Logon tag `789` through `${inboundSeqNum()}`. |
| `--retry-logon-sequence` | off | Retry recognized Logon sequence rejections. The retry derives both sequence numbers from the rejection; the client also aligns to a higher sequence on the successful Logon response. |
| `--logon-sequence-retries N` | `3` when retry is enabled | Maximum retries after the first Logon. Requires `--retry-logon-sequence`; must be positive. |
| `--connect-timeout-seconds SECONDS` | `5` | Maximum time to establish the TCP connection; nonnegative number. |
| `--send-timeout-seconds SECONDS` | `5` | Maximum elapsed time to send one complete FIX message; nonnegative number. |
| `--logon-timeout-seconds SECONDS` | `5` | Maximum wait for a successful Logon response; nonnegative number. |
| `--logout-timeout-seconds SECONDS` | `5` | Maximum wait for the gateway Logout response when the client generates Logout; nonnegative number. |
| `--response-quiet-period-ms MS` | `250` | Quiet period for draining responses after an invalid explicit Logout; nonnegative number of milliseconds. |
| `--response-drain-timeout-seconds SECONDS` | `5` | Maximum wait without a newly matched outcome for pending application requests before Logout. Each matched outcome restarts the wait. Unanswered requests are reported and make the run partial/red; nonnegative number. |
| `--echo-sent-fix` | off | Log every complete outbound FIX message, with `|` for SOH. |
| `--report-heartbeats` | off | Log inbound Heartbeat messages. |
| `--report-execution-reports` | off | Log every inbound Execution Report. |
| `--progress-interval N` | `10000` | Log repeat-block and matched-outcome progress at this positive interval. |
| `--colour MODE` | `auto` | Console colors: `auto` when stderr is a terminal, `always`, or `never`. Use `always` when piping output through `tee`. |
| `--verbose` | off | Enable debug logging, including outbound FIX messages unless `--echo-sent-fix` already logs them. |

Timeouts accept nonnegative numeric values. Integer options shown as `N` or `PORT` must be positive. `--logon-sequence-retries` is valid only with `--retry-logon-sequence`.

## Response tracking and exit status

The client matches Execution Reports and rejects to outstanding requests by `ClOrdID(11)` or `RefSeqNum(45)`. It refuses to overwrite a `ClOrdID` that is already waiting for a response; each order, replace, and cancel needs a distinct ID. At Logout, unanswered requests are listed (up to 20 IDs, followed by a count of any others). Since the venue currently ignores `35=G`, amend requests remain pending and make an amend example finish red after the drain timeout.

The summary is green only when the run completes cleanly. It is red for a nonzero exit, skipped input, a FIX rejection, a fatal session error, or unresolved application requests. A Logon sequence-retry warning alone does not make the run red.

The summary ends with four figures about sending:

| Figure | Meaning |
|---|---|
| `offeredPerSecond` | Application requests sent per second, from the gateway's Logon to the last request sent. |
| `answeredPerSecond` | Application requests answered per second, from the gateway's Logon to the last answer. It equals the offered rate when the gateway keeps up, and falls below it when the gateway does not. |
| `socketSendSeconds` | The total time spent handing application requests to the socket. |
| `sendsThatWaited` | How many of those sends took longer than a millisecond because the socket had no room. |

## Sending as fast as a gateway accepts

The client does not pause between messages. It sends each message as soon as it is built, with `TCP_NODELAY` set so that the kernel does not hold a message back to combine it with the next, and a separate thread reads the gateway's replies at the same time. A gateway that cannot keep up stops reading, its socket fills, and the client's sends then wait until it reads again: the client is held back by the gateway, which is what a saturation test must show. `socketSendSeconds` and `sendsThatWaited` say how much of that happened.

A send that cannot be completed within `--send-timeout-seconds` fails the session. The default of 5 seconds is too short for a gateway that is deliberately overloaded, so give a saturation run a longer limit, such as 120 seconds.

One client process sends roughly 18,000 to 60,000 orders a second, depending on the core it runs on and on how busy the gateway is. Run several clients, one to a core and each with its own SenderCompID, to offer more than one process can. `scripts/perf_run.py --clients N` does this.

| Exit code | Meaning |
|---:|---|
| `0` | Clean completion. |
| `1` | Partial failure, such as skipped input or requests without a matched outcome. |
| `2` | File I/O error. Argparse also uses its usage-error status for invalid command-line arguments. |
| `3` | Connection failure. |
| `4` | File processing or Logon failure. |
| `5` | FIX session or protocol failure. |

## A member session for the test harness

`fix_session_client.py` is a second program in this directory. It keeps one FIX session open as a member would, for `scripts/ha_test.py` to drive while a scenario runs. It reads commands from its standard input, one to a line:

| Command | What it does |
|---|---|
| `orders N` | Sends N New Order Single messages. Their ClOrdIDs are `ord1`, `ord2`, and so on, numbered on from the last order sent, or from `--first-order-number`. While 10,000 orders are unanswered the client waits, and sends the rest as answers arrive; see below. |
| `resend B E` | Sends a ResendRequest for the gateway's messages numbered B to E, with E as 0 meaning everything after B. What comes back is recorded like every other message; messages already received change nothing in the session's numbering. |
| `logout` | Sends a Logout, waits up to 10 seconds for the gateway's, and exits. |

**Why the client limits the orders it has unanswered.** The gateway closes the connection of a member that does not
read what the gateway sends it: when 65,536 messages are waiting to be written to one member, the gateway takes the
member to have stopped reading. The client's reading thread shares the Python interpreter with the thread that sends
orders, so a burst of hundreds of thousands of orders, sent as fast as the client can, gets far enough ahead of the
reading for the gateway to give up. The client therefore counts an order as unanswered from when it is sent until its
first execution report (New or Rejected), a Reject or a BusinessMessageReject arrives, and stops sending while 10,000
are unanswered. A report sent again with PossDupFlag=Y answers nothing new and is not counted.

When its standard input ends, the session stays open until the gateway logs it out or the process is killed. Killing it is how a scenario drops a member without a Logout.

It writes every message it receives, as it arrives, to the file named by `--received`. Each message is one line of JSON, an object mapping each tag to its value; where a tag repeats inside a repeating group, the first value is the one written.

It keeps to the session rules a member keeps to:

- It answers heartbeats and test requests. It sends a heartbeat after a heartbeat interval in which it sent nothing, and a test request after one in which it received nothing.
- By default its Logon carries ResetSeqNumFlag=Y and both directions are numbered from 1. With `--keep-sequence-numbers` it does not ask for a reset, and starts from the numbers in the file named by `--sequence-store`. That file holds its next outbound number and the number it next expects from the gateway, and is rewritten every time either changes, so a session killed at any moment leaves the numbers it had reached.
- When a message arrives numbered above the number it expects, the Logon included, it sends one ResendRequest from the number it expects. It takes the messages sent again (PossDupFlag=Y) and the gap fills until the gap is closed. `--next-expected-inbound N` starts it expecting N, whatever the file says, so that a test can make such a gap on purpose.
- A message numbered below the number it expects and not marked PossDupFlag=Y ends the session as a failure.
- It answers the gateway's ResendRequest with a gap fill to its next number: a member's orders are not sent twice.

| Exit code | Meaning |
|---:|---|
| `0` | The session ended with a Logout, sent by either side. |
| `2` | The session could not be established: no connection, or no Logon from the gateway. |
| `3` | The session failed after logon, or the gateway's answer to a Logout did not come within 10 seconds. |

`--help` lists every option.
