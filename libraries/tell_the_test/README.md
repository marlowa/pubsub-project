# tell_the_test

A program tells the test that started it what has happened, as data, so that the test need not read the program's log.

It has two ends. The program's end is C++17. The test's end is one Python module, for Python 3.12 or later. Neither needs
anything but the standard library of its language. It runs on Linux.

## Why

A test that starts several programs often finds out what they did by searching their logs. That goes wrong in three ways:

- A log message is written for people. Once a test searches for its words, nobody can safely improve them.
- A line that is not in the log may never have been written, or may not have been written *yet*. The test cannot tell which,
  so it sleeps, and hopes that it slept for long enough.
- If the program stops writing a line that a test expects never to see, the test goes on passing and checks nothing.

With this library the program connects to the test and sends it **events**, which have fields and not sentences. And the test
can ask a program: **have you told me everything?** The program answers when it has dealt with everything that came before
the question. One connection delivers its messages in order, so when the answer arrives, every event sent before it has
arrived too. The test can then check that something did *not* happen, without sleeping.

## In the program

Give each kind of event a number and write its fields in order:

```cpp
#include <tell_the_test/SocketEventChannel.hpp>

struct TookCharge {
    static constexpr int16_t message_id = 1;
    std::string server;
    int64_t after_silence_of_ms{0};

    void write_fields(tell_the_test::FieldWriter& writer) const {
        writer.write_string(server);
        writer.write_integer(after_silence_of_ms);
    }
};
```

Connect if a test started the program, report events as they happen, and answer the test's questions at the end of each
turn of the main loop, when everything that had arrived has been dealt with:

```cpp
tell_the_test::SocketEventChannel events("B", 1, "main");  // name, which copy of the program, and thread
if (test_port != 0) {
    events.connect_to_test("127.0.0.1", test_port);
}

while (running) {
    // ... wait for something, on events.file_descriptor() as well, and deal with it ...
    events.send(TookCharge{"B", 1000});
    events.answer_questions();
}
```

When no test is connected, `send` tests one flag and does nothing else, so the calls can stay in the program. The program
never waits for the test. A test that stops reading, or goes away, loses the connection, and the program carries on.

A channel belongs to one thread. A program with several threads that report events gives each a channel of its own.

Numbers 140, 141 and 142 are the library's own. Use any others.

## In the test

Write the same event as a Python class, with the same number and the same fields in the same order. A field is a `str`, an
`int` (`write_integer`) or a `bool` (`write_truth`).

```python
from dataclasses import dataclass

from tell_the_test import Event, TestEventListener, message_of

@dataclass
class TookCharge(Event):
    MESSAGE_ID = 1
    server: str
    after_silence_of_ms: int

listener = TestEventListener([TookCharge])
# ... start the servers, giving each listener.port ...

since = listener.mark()
server_a.kill()
assert listener.wait_for(message_of(TookCharge, server="B"), timeout=5.0, since=since)
assert listener.settle("B")                       # B has told the test everything
listener.check()                                  # and nothing went wrong on the way
took_charge = [e for e in listener.events[since:] if isinstance(e.message, TookCharge)]
assert len(took_charge) == 1
```

Anything that would weaken a test fails it: a message that cannot be read, an event the test does not know, a program that
does not answer, or a program that loses its connection and carries on running.

## The example

`example/` has a pair of servers of which only one may be in charge, and a test of them that never sleeps. Its last test puts
a fault in on purpose, to show that the check before it can fail.

## Building it

```
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

In a larger CMake project, use `add_subdirectory` and link to `tell_the_test_sockets`. The Python end is the two files in
`python/`; put that directory on the test's import path.

A program that already has its own connections and message loop can leave the sockets out: link to `tell_the_test`,
implement `EventSenderInterface`, and give it to an `EventChannel`.

## Licence

Apache License 2.0; see `LICENSE`.
