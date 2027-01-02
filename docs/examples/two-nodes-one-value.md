# Two nodes, one value

This is the task most deployments start with: one node owns a value, another node mounts it
over a link and uses it. Node B owns `/sensor/temp`. Node A mounts B, binds its own sink
`/display/temp` to B's source, then writes and reads B's vertex by path. The program is
[`two_nodes_one_value.cpp`](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/core/examples/two_nodes_one_value.cpp).
CI builds it and runs it as the `example_two_nodes_one_value` test, so every call on this
page is today's interface.

```{mermaid}
flowchart LR
  accTitle: Node A mounts node B and binds a sink to B's source
  accDescr: Node B holds the source vertex /sensor/temp. Node A mounts B at /net/mem/b over a link. A subscriber edge on B's source delivers each write over the link to A's sink vertex /display/temp, and A reads and writes B's vertex through the mount.
  subgraph B["node B"]
    S("/sensor/temp"):::vertex
    MA("/net/mem/a"):::vertex
  end
  subgraph A["node A"]
    MB("/net/mem/b"):::vertex
    D("/display/temp"):::vertex
    APP(["application"]):::app
  end
  S -- ":subscribers[] edge" --> MA
  MA == "link · FWD{WRITE}" ==> D
  APP -. "read / write through the door" .-> MB
  MB == "link" ==> S
```

Rounded boxes are vertices, the stadium is A's application, thick edges are the link, and the
dotted edge is a request A's application makes through its own graph.

## What you need

- The C++ core built with the net plane on (`LIBTRACER_NET_PLANE`, the default). See
  [Getting started](../getting-started.md).
- A link between the nodes. The program uses `loopback_channel_t`, the in-process link: a frame
  sent on one end is delivered on the other end's receive thread, as a socket link delivers it.
  On real hardware it is a [UDP, TCP, WebSocket or CAN link](../concepts/transports.md); only the
  constructor changes.

## 1. Two nodes, one vertex each

Each node is a `graph_t` with a `fwd_router_t`. B registers the source, A registers the sink.
The program registers a second sink, `/display/copy`, for step 3b.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 1. Two nodes."
:end-before: "// 2. Mount"
```

## 2. Link A to B, and mount it

`attach_link` registers the link under a **mount run**, the path by which this node reaches the
other one, and registers the **connection vertex** at that path. A reaches B under
`/net/mem/b/…`, and B reaches A under `/net/mem/a/…`. From here on, any path through the mount
is a path on the other node: `/net/mem/b/sensor/temp`, spelled on A, is B's `/sensor/temp`.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 2. Mount"
:end-before: "// A's application watches"
```

`attach_link` returns `false` and registers nothing when the name cannot be addressed or the
table cannot grow. Check it. With a `transport_vertex_t`, a write of a connection SPEC to
`/net/<module>/conn` creates the link and its connection vertex instead, and the mount run is
`net/<module>/<name>`; the rest of this page is the same.

A's application watches its own sinks with an ordinary local `subscribe`. A delivery that
crosses the link lands as a local write on A, so nothing on A's side knows it came from B.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// A's application watches"
:end-before: "// 3a."
```

## 3. Subscribe A's sink to B's source

A subscription is a write into the producer's `:subscribers[]` field. There are two ways to make
the edge today, and they make the same edge.

### 3a. From A, the consumer: an append through the mount

A writes the append with its own graph, on a path object below the connection vertex
`/net/mem/b`. The connection vertex is a **door**: A has no vertex at `/net/mem/b/sensor/temp`,
so the write goes through the mount to B, and nothing is made on A. The payload is an empty
`SUBSCRIBER{}`: a record that names no target means its writer. The return route, the pending
handle's `reply_to`, is A's sink, so B composes the target from the link the request came over
and that route, and every later write lands on the sink. A `PATH` in the record would be read
from B's root, not A's.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 3a."
:end-before: "// 3b."
```

The `pending_t` handle is the caller's own storage for the one outstanding request. Its sink
runs once, with B's reply, on the thread that delivered it. Nothing in the library waits or times
out. When your application stops waiting, it calls `handle.cancel()` from its own clock.

### 3b. From B, the producer: `graph_t::subscribe`

When B's application wires the edge itself, `graph_t::subscribe` takes B's local source and a
target path through B's mount of A. The router splits the path at the mount, so the
application never spells the link and the route apart.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 3b."
:end-before: "// 4."
```

A plain local write at B now reaches both of A's sinks.

## 4. Write and read B's vertex from A

A remote write and a remote read are `node_a.write` and `node_a.read` on the same path object.
The write payload is one whole TLV. The read takes a pending handle and answers `nullopt`: the
value is B's to give, and its reply is a `FWD{REPLY}` frame handed to the handle's sink, whose
result child is the TLV B stores. A write without a handle is sent asking for no reply.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 4."
:end-before: "channel.shutdown()"
```

The write lands on B's vertex, so B's subscribers see it, and A's sink receives it back as a
delivery.

```{admonition} Interim until #1946
A read without a pending handle answers `NOT_FOUND` below a door, because it has nothing to wait
on, and a reply to a handle-less write that a hop beyond the first still sends reaches the
router's `on_reply` sink. #1946 (the reply is a remote write; AWAIT and REPLY retire) ships in
the same release and closes both.
```

## What the program prints

```text
A subscribes /display/temp to B's /sensor/temp:
  [ok] the append went through the door toward B
  [ok] B acknowledged the subscription
B binds its /sensor/temp to A's /display/copy:
  [ok] subscribe resolved the mount and admitted the edge
B writes /sensor/temp locally:
  [ok] A's /display/temp received 21.5C
  [ok] A's /display/copy received 21.5C
A writes B's /sensor/temp through the mount:
  [ok] the write went through the door toward B
  [ok] B acknowledged the write
  [ok] the write came back to A's sink as a delivery
A reads B's /sensor/temp through the mount:
  [ok] the read went through the door toward B
  [ok] the reply carries 22.0C
two nodes, one value OK
```

## What the library does not do

- It does not re-make a temporary edge. A link going down evicts the temporary edges that deliver
  over it, both of these among them; the application subscribes again when the link is back, or
  sets `permanent` in the record's `delivery_policy`
  ([05 §Entry lifetime](../reference/05-protocol-tlvs.md#entry-lifetime)).
- It does not retry a request or time it out. The application owns the deadline and calls
  `cancel`.
- It does not authenticate the peer or gate anything here: this node is open. To restrict what
  B lets A reach, see [Security](../concepts/security.md).

## Pitfalls

- **Symptom:** the append succeeds but no delivery reaches A. **Cause:** no `reply_to` on the
  pending handle, so the router spelled a one-off return route for the reply, and the edge
  delivers there. **Fix:** pass the sink as `reply_to`.
- **Symptom:** `subscribe` returns `INVALID_PATH`. **Cause:** the target names a mount it
  cannot deliver through: the mount itself with nothing below it, a bus link's own name, or a
  peer on a bus that answers no session for its peers (CAN). **Fix:** spell the target from this
  node's root, through a directed link's mount run, or through a TCP or WebSocket server's peer.
- **Symptom:** a write or read through the door returns `BACKPRESSURE`. **Cause:** the pending
  handle is still armed with an earlier request. **Fix:** one handle per outstanding request;
  reuse it after its sink has run or after `cancel`.
- **Symptom:** a read below the door returns `NOT_FOUND`. **Cause:** the read took no pending
  handle, and the synchronous form answers only for local vertices. **Fix:** pass a handle.

## Source

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:linenos:
```

See also: [Transports](../concepts/transports.md) ·
[subscriptions](../concepts/graph/subscribe.md) ·
[fwd-router module](../modules/fwd-router.md) ·
[composition over the network](../reference/18-composition-over-the-network.md).
