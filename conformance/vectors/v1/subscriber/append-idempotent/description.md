# subscriber/append-idempotent

FWD{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x, SUBSCRIBER{ target=/x } }: a
subscriber append, as a requester retries it after its reply was lost.

**Behavioural expectation** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§9.7 item 2): the same party (the same arrival link, caller and return route) sending these bytes
twice installs **one** edge, and both appends answer the same entry: the second REPLY is
byte-identical to the first (`subscriber/append-returns-identity`). One write to `/sensor/temp`
then delivers once, not twice. Another party sending the same bytes holds an entry of its own, and
so does the same target with another `delivery_policy`.

The codec harnesses check the round-trip. The behaviour is bound by the C++ suite
`cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`, `test_retry_is_idempotent`),
because neither binding has a graph.

```
0f403d00010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106000200017804400600060002000178
```
