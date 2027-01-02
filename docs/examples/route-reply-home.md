# The `src` you accumulated is the way home (L4 routing)

Every hop that stripped a `dst` mount run prepended its own name for the inbound link to `src`.
By the time the request reaches the terminus, `src` spells the whole way back — in the frame, in
the hands of the node that has to answer. So the terminus answers with one write, `FWD{WRITE}`
with `dst = the request's src`, and sends it back over the bidirectional link the request arrived
on; each hop retraces its own link the same way, consuming one mount run of that `dst` as it goes.
**No correlation table is needed on any hop**
([RFC-0030](https://github.com/avatarsd-llc/libtracer/blob/main/docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§8, `CONTEXT.md` §Path-as-route). A request whose `src` is empty asks for no reply, and no hop
grows it.

That is the other half of the statelessness on [the multi-hop page](route-multi-hop.md). A
forwarder with a request table would need an entry per in-flight request, a timeout to reap it,
and a policy for what happens when it overflows.

## What to notice

- **The `src`→`dst` handoff is asserted directly.** The example re-encodes the `PATH` child of
  each frame and compares: the request's `src` is `/app`, and the reply's `dst` is `/app`.
- **The reply is a write.** Its opcode is `WRITE`, its own `src` is empty (a reply asks for no
  reply), and its payload is the value the terminus read.
- **Its `PATH_REF_REVERSE` child names the responder.** The terminus seeds it with its PAIR for
  `/sensor/temp`, the responder's address from the origin's vantage, which is how an answer
  carries its provenance without a separate field.
- **The route terminates by running out.** At the origin, `app` names no child, so the write
  lands in `/app/ret`, the origin's own vertex. Nothing marks a frame as "the last hop"; the
  address does. A host-API request through a door names a pending record's token instead, and
  the reply reaches that record ([two nodes, one value](two-nodes-one-value.md)).
- **Neither node stored anything.** Both routers report zero bindings after the round trip.
- **This target needs the FWD net plane.** It is built only when `LIBTRACER_NET_PLANE` is on
  (the default). Nothing in it is conditional at run time.

## Source

```{literalinclude} /cpp/core/examples/route_reply_home.cpp
:language: cpp
:linenos:
```

See also: [fwd-router module](../modules/fwd-router.md) ·
[communication flows](../reference/04-communication-flows.md) ·
[views and ownership](../reference/08-views-and-ownership.md) ·
[the source route](route-dst-is-source-route.md) ·
[terminus or forward](route-terminus-or-forward.md).
