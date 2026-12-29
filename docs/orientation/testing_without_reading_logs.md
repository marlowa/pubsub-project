# Testing a system of several processes without reading its logs {#testing_without_reading_logs}

This note is about testing a system made of several running programs, where a test starts the programs, does something to
them, and has to find out what they did. It describes a way of doing that which does not search log files. The method does
not depend on what the system is for, or on its language. The last section gives the figures from this project, which
uses it.

## 1. What goes wrong when a test reads a log

The usual way to test such a system is to start it, do something, and then search the log files for a phrase such as
"became leader". It is easy to begin with, because the log is already there. It has five faults, and they get worse as
the number of tests grows.

- **The wording can no longer be changed.** A log message is written for a person. Once a test searches for it, anyone who
  improves the wording breaks a test, usually without knowing that the test exists.
- **A check can stop checking and still pass.** Suppose a test requires that an error message does not appear, or examines
  every line of a certain form. If the program stops writing that message, or words it differently, the test finds
  nothing wrong for ever after.
- **The log is late.** Most logging libraries write in the background so as not to slow the program. A line that is
  missing from the file may be missing because the thing did not happen, or because it has not been written yet.
- **The absence of something cannot be shown.** To check that a second leader was not chosen, such a test waits a few
  seconds and then looks. If the wait is short, it misses a leader chosen late. If it is long, every run pays for it. No
  length of wait makes it a proof.
- **A failure is hard to read.** When the phrase is not found, the program may be wrong, or the test may have looked in
  the wrong file, too early, or for the wrong words.

## 2. The method

### 2.1 First check what a user of the system receives

Many facts that tests look for in a log can be seen from outside. If a request was refused, the client received a refusal.
A test that checks what the client received is checking what the system promises. A test that checks the log is checking
what the system says about itself, and the two can differ: a program can log that it sent an answer and fail to send it.

So the first question about any check is whether a user could see the fact. If so, the test client is made to record what
it receives, and the test checks that.

### 2.2 For the rest, have the program tell the test

Some facts cannot be seen from outside: which of two copies of a program is in charge, or whether a copy that was
restarted has caught up. For these, the program sends the test a small message, called here a **test event**.

A test event is data, not a sentence. It has a type and named fields, such as `RoleChanged` with the program's name and
its new role. The types are defined in one file, from which the code to write them and the code to read them are both
generated. That file is the whole agreement between the programs and the tests. Removing a field that a test uses breaks
the test loudly, and changing the wording of a log message breaks nothing.

The test opens a listening socket before it starts the programs, and gives each program the address in its configuration.
Each program connects, says who it is, and sends its events on that connection. A socket is better than a file here for
one reason: the test can ask a question on it, which section 2.3 depends on.

### 2.3 Prove that something did not happen by asking, not by waiting

This is the most useful part of the method.

A test that needs to know that something did not happen sends the program a request, called here a **checkpoint**, on the
same connection the events arrive on. The thread that sends the events answers it when it reaches it. A connection
delivers messages in the order they were sent, so when the answer arrives, every event that thread sent before it has
arrived too. If the event the test fears is not among them, it did not happen before the checkpoint.

A checkpoint says only that nothing has happened *so far*. So the test must first know that the program has dealt with
whatever might have caused the fault. The complete check has three steps:

1. Do the thing that might cause the fault.
2. Wait for an event which shows that the program has dealt with it.
3. Ask for a checkpoint, and then check that the unwanted event has not arrived.

In outline:

```python
send(duplicate_order)
events.wait_for(OrderRefused, order=duplicate_order)
events.checkpoint("engine")
assert events.count(OrderAccepted, order=duplicate_order) == 1
```

There is no length of time in this check. It takes as long as the program takes, and no longer. The only time limit is
the one after which a program that never answers fails the test.

Sometimes the fault would come from a timer, and nothing happens that shows the danger has passed. The test then does
have to wait for as long as the timer could take, but a checkpoint after the wait still removes any doubt about whether
an event was sent and has not arrived.

## 3. Rules that make it reliable

**Do not assume an order between threads.** Events from one thread arrive in the order that thread sent them. Between two
threads, or two programs, there is no such order, and a test that relies on one will fail now and then. Give each thread
that sends events a connection of its own, and ask for a checkpoint from each thread whose silence matters.

**Test the program that is shipped.** Turn events on by configuration, not by a separate build. Otherwise the program that
was tested is not the program that people use. When events are off, the cost is one test of whether the connection exists,
at each place that could send one.

**Keep events off the busiest path.** Changes of role, connections and restarts are rare, and an event for each costs
nothing that matters. An event for every request is another matter. Measure the speed with events turned off, before and
after adding them.

**Never let the program wait for the test.** A program hands an event over to be sent and carries on. If the test stops
reading, the connection is closed and the test fails.

**Make the test fail when it loses its source of events.** Silence must never look like success. If a program's connection
closes while the program is still running, or a message cannot be read, or a checkpoint is not answered, the test fails
and names the program.

**Ask for the present state on connecting.** A program may have changed role before its connection to the test was made. It
therefore reports the role it has when the connection is made, and not only the changes after that.

**Say which life of a program an event belongs to.** A test that kills and restarts a program receives events from both. If
each program gives its process number when it connects, the test can tell them apart, and can also tell a connection that
closed because the program was killed from one that closed when it should not have.

**Make every check fail once.** Before trusting a new check, put a fault in the program on purpose and see the check catch
it. This matters most for a check that something did not happen, because one that looks for the wrong event always passes.

## 4. What it does not do

**It does not remove mistakes about timing from a test.** It gives the test something exact to wait for, but the author
still has to choose the right thing. A test that waits until a client has connected, when it needed to wait until the
client had caught up, still fails now and then.

**It does not replace the log.** The log is still what a person reads to find out why a test failed.

**It is not for messages whose wording is what matters.** If a program must tell its operator why it refuses to start, a
test that reads that message is right to do so. Mark the message in the source as one a test reads.

**It costs something to build.** It needs a definition of the events, code to read and write them, a listener, and changes
in each program. For one program with a few tests, checking what the user receives is usually enough. It repays its cost
when there are several programs, when faults are put in on purpose, and when the tests must show that something did not
happen.

## 5. How to begin in an existing project

A small library that does what this document describes is in `libraries/tell_the_test`. It can be used by itself, in C++
programs tested from Python, and its [README](../../libraries/tell_the_test/README.md) and example show how.

1. List every place where a test reads a log. For each, write down the fact it proves and whether a user could see it.
2. Move the ones a user could see to the test client. This needs no change to the programs.
3. Build the connection, one event and the checkpoint, and use them for one check that something happened and one that
   something did not.
4. Move the rest one kind at a time. Make each new check fail on purpose before removing the old one.
5. Prove that it is finished: change the wording of every log message on purpose, and run the tests. They should all pass
   except those that are meant to read a message.

## 6. The figures from this project

This project runs many programs together and tests them by killing, stopping and cutting off one or more of them.
Its [design](../availability/test_events.md) and its [inventory](../availability/test_events_inventory.md) hold the detail.

- There were 171 places where the tests read a log. The inventory gave 125 of them to test events and 33 to what a client
  receives. The other 13 were files the test can read directly, records that are not logs, and helpers no longer needed.
- 67 log messages carried a comment warning that a test depended on their exact words.
- One check examined lines that the program no longer wrote, and so passed every time while checking nothing. Listing
  what every check proved is what brought it to light.
- For the final proof, 27 messages that tests had read were reworded so that no phrase of two characters survived. The
  tests gave the same results as with the original wording. As a control, the three messages that tests are meant to read
  were reworded as well, and two tests that read them then failed.
- The cost with events turned off was measured at each step that added some, as the time from an order being sent to its
  answer arriving. The step that added the connection left the median at about 108 microseconds, as it was before, and
  no later step changed it.
