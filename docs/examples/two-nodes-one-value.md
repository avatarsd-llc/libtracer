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
  APP -. "originate READ / WRITE" .-> MB
  MB == "link" ==> S
```

Rounded boxes are vertices, the stadium is A's application, thick edges are the link, and the
dotted edge is a request A's application originates.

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

A sends the append through its mount with the router's `originate`. The payload is an empty
`SUBSCRIBER{}`: a record that names no target means its writer. The return route, `reply_to`, is A's
sink, so B composes the target from the link the request came over and that route, and every later
write lands on the sink. A `PATH` in the record would be read from B's root, not A's.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 3a."
:end-before: "// 3b."
```

The `origin_t` record is the caller's own storage for the one outstanding request. Its sink runs
once, with B's reply, on the thread that delivered it. Nothing in the router waits or times out.
When your application stops waiting, it calls `router_a.cancel(record)` from its own clock.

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

A remote write and a remote read are `originate(WRITE)` and `originate(READ)` on a path through
the mount. The write payload is one whole TLV. The read's reply is a `FWD{REPLY}` frame handed to
the record's sink, whose result child is the TLV B stores.

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:start-at: "// 4."
:end-before: "channel.shutdown()"
```

The write lands on B's vertex, so B's subscribers see it, and A's sink receives it back as a
delivery.

```{admonition} Where this gets simpler
#1944 (host-API read and write below a connection vertex reaches the remote) makes the plain
host API walk through a mount. A's step 3a and step 4 become `node_a.subscribe`,
`node_a.write` and `node_a.read` on `/net/mem/b/sensor/temp`. The `originate` door, its record
and the hand-built `SUBSCRIBER` payload retire. This page changes with it.
```

## What the program prints

```text
A subscribes /display/temp to B's /sensor/temp:
  [ok] the append was routed toward B
  [ok] B acknowledged the subscription
B binds its /sensor/temp to A's /display/copy:
  [ok] subscribe resolved the mount and admitted the edge
B writes /sensor/temp locally:
  [ok] A's /display/temp received 21.5C
  [ok] A's /display/copy received 21.5C
A writes B's /sensor/temp through the mount:
  [ok] the write was routed toward B
  [ok] B acknowledged the write
  [ok] the write came back to A's sink as a delivery
A reads B's /sensor/temp through the mount:
  [ok] the read was routed toward B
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

- **Symptom:** the append succeeds but no delivery reaches A. **Cause:** no `reply_to`, so the
  router spelled a one-off return route for the reply, and the edge delivers there. **Fix:** pass
  the sink as `reply_to`.
- **Symptom:** `subscribe` returns `INVALID_PATH`. **Cause:** the target names a mount it
  cannot deliver through: the mount itself with nothing below it, a bus link's own name, or a
  peer on a bus that answers no session for its peers (CAN). **Fix:** spell the target from this
  node's root, through a directed link's mount run, or through a TCP or WebSocket server's peer.
- **Symptom:** `originate` returns `BACKPRESSURE`. **Cause:** the record is still armed with
  an earlier request. **Fix:** one record per outstanding request; reuse it after its sink has
  run or after `cancel`.

## Source

```{literalinclude} /cpp/core/examples/two_nodes_one_value.cpp
:language: cpp
:linenos:
```

See also: [Transports](../concepts/transports.md) ·
[subscriptions](../concepts/graph/subscribe.md) ·
[fwd-router module](../modules/fwd-router.md) ·
[composition over the network](../reference/18-composition-over-the-network.md).
