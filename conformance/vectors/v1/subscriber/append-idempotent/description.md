# subscriber/append-idempotent

FWD{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/x, SUBSCRIBER{ target=/x } }: a
subscriber append, as a requester retries it after its reply was lost.

**Behavioural expectation** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§9.7 item 2, as amended by
[RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md)
Amendment 3, rule 7): the target `/x` is a vertex on the producer (Amendment 2, rule 1). Sending these
bytes twice installs **one** edge, and both appends answer the same entry: the second REPLY is
byte-identical to the first (`subscriber/append-returns-identity`). One write to `/sensor/temp`
then delivers into `/x` once, not twice. Who sends the second append does not matter
([`duplicate-other-party`](../duplicate-other-party/description.md)), and the same target with another
`delivery_policy` replaces the entry
([`same-target-replaces`](../same-target-replaces/description.md)). On a producer with no `/x` the
append is refused `tr::path::not_found`
([`target-unresolved`](../target-unresolved/description.md)).

The codec harnesses check the round-trip. The behaviour is bound by the C++ suite
`cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`, `test_retry_is_idempotent`),
because neither binding has a graph.

```
0f403d00010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106000200017804400600060002000178
```
