# Step 4: two nodes over a link

**What you'll build:** the first program's two nodes, now joined by a UDP link on the loopback
interface. Node A writes `/sensor/temp`; node B's `/mirror/temp` receives each value in a
datagram.

**Time:** 15 minutes. **You need:** [the first program](first.md) and
[step 1](ladder-pubsub.md).

CI builds and runs this program as `example_ladder_two_nodes`. It needs the UDP transport
(`LIBTRACER_TRANSPORT_UDP`, on by default).

## The code

```{literalinclude} /cpp/core/examples/ladder_two_nodes.cpp
:language: cpp
:linenos:
```

## The code, step by step

**1. Two nodes.** The same two graphs and routers as in the first program. They use the
build's default memory here, so that the step adds one thing only.

**2. A callback on node B.** A real link has its own receive thread, so B's callback runs on
that thread, not inside A's `write`. The callback records the value under a mutex and wakes
`main`. This is the one place in the ladder that needs a thread primitive, and the reason is
the link, not the library.

**3. The link.** `udp_transport_t` is one UDP socket. Node B binds port 0, so the system picks
a free port, and names no peer: it learns its peer from the first datagram that arrives. Node A
binds its own free port and sends to B's. `attach_link` is the same call as in the first
program; only the type of the link changed.

```{literalinclude} /cpp/core/examples/ladder_two_nodes.cpp
:language: cpp
:start-at: "// 3. B listens"
:end-before: "// 4. The first"
```

The links are declared after everything they call into, so they are destroyed first, and
their receive threads stop before the routers, graphs and callback go away.

**4. The subscription.** The `subscribe` line is the first program's, unchanged. Each
write of `/sensor/temp` is sent to B as one datagram, and B's router writes it into
`/mirror/temp`, which runs the callback. `main` waits until the callback has seen the value it
wrote. The five-second limit is not a timing assumption: on loopback the datagram arrives in
microseconds, and the limit only turns a lost datagram into a failed run instead of a hung one.

## Expected output

```text
node A: write /sensor/temp = 21
node B: /mirror/temp = 21
node A: write /sensor/temp = 22
node B: /mirror/temp = 22
```

## Running it as two processes

The two nodes share a process here so CI can run the program as one test. Split them by
moving node B and its link into a second program, giving B a fixed port
(`udp_transport_t at_b(9000, "", 0)`), and pointing A at that port. Nothing else changes: the
routers only see a link.

## What this step leaves out

- **Reading a remote value and getting a reply.** A read through a door with a
  `graph::pending_t` reaches the remote, but its reply arrives as a raw `FWD{REPLY}` frame the
  caller must decode. A page for it waits until the reply has a readable form.
- **A link created by configuration, and a secure link.** These are steps 5 and 6, tracked in
  [#3420](https://github.com/avatarsd-llc/libtracer/issues/3420) (ladder steps 5 and 6: mount
  a remote graph, a secure link).
- **ESP-IDF.** This step needs the target's network brought up first, so it has no ESP-IDF
  variant yet; [one link](esp-idf-one-link.md) shows a UDP link on ESP-IDF.

## Next

The [examples index](index.md) lists the behaviour notes for each module, one concept per
program.
