# subscriber/append-idempotent

FWD{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/~o00000001000000000001, SUBSCRIBER{ target=/x } }: a
subscriber append, as a requester retries it after its reply was lost.

**Behavioural expectation** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.7 item 2, as amended by [RFC-0021](../../../../../docs/spec/rfcs/0021-wire-subscriber-target-frame-of-reference.md) Amendment 3, rule 7): the
target `/x` is a vertex on the producer (Amendment 2, rule 1). Sending these bytes twice installs
**one** edge, and both appends answer the same entry: the second reply write is byte-identical to the
first (`subscriber/append-returns-identity`). One write to `/sensor/temp` then delivers into `/x`
once, not twice. Who sends the second append does not matter
([`duplicate-other-party`](../duplicate-other-party/description.md)), and the same target with another
`delivery_policy` replaces the entry
([`same-target-replaces`](../same-target-replaces/description.md)). On a producer with no `/x` the
append is refused `tr::path::not_found`
([`target-unresolved`](../target-unresolved/description.md)).

The `src` is the requester's reply path (§8.2): here its token alone. A retry re-arms a pending
record, so a real retry carries a fresh token; the terminus's idempotence does not depend on the
token, and both answers carry the same identity.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 86 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 52 00` | FWD, PL=1, body length 82 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 0C 00` | PATH `dst`, PL=0, body length 12 |
| 13 | `06 "sensor"` | NAME 1 |
| 20 | `04 "temp"` | NAME 2 |
| 25 | `10 40 14 00` | FIELD `:subscribers[]`, PL=1, body length 20 (NAME `subscribers`, VALUE index_mode `0x01` ELEMENT append) |
| 49 | `06 00 17 00` | PATH `src`, PL=0, body length 23 |
| 53 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 76 | `04 40 06 00 06 00 02 00 01 78` | SUBSCRIBER{ PATH `/x` } — the target is the producer's vertex `/x` |

The codec harnesses check the round-trip. The behaviour is bound by the C++ suite
`cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`, `test_retry_is_idempotent`),
because neither binding has a graph.

```
0f405200010001000106000c000673656e736f720474656d701040140002000b007375627363726962657273010001000106001700167e6f303030303030303130303030303030303030303104400600060002000178
```
