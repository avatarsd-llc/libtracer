# field/element-generation

FIELD{ NAME "subscribers", VALUE u32=0, VALUE u32=1, index_mode=ELEMENT }: `:subscribers[0]`
naming the entry whose generation is `1`.

**Behavioural expectation** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)
§9.7 item 3): an `ELEMENT` level may carry a second `VALUE` after its `index`, a `u32` generation.
The address then names that one entry. A read, a replace and a clear all resolve it only while slot
`0` holds generation `1`, and answer `tr::path::not_found` once the entry was cleared or its slot
reused. The generation is exactly 4 bytes, and a selector carries at most one: any other width, a
second one, or one that does not follow an `ELEMENT` index is `tr::path::invalid`. An `index` above
65535, or wider than its `u32`, names no entry (`tr::path::not_found`).

The generation is the one `subscriber/append-returns-identity` answered, so this selector reads,
then clears, the entry that append installed. The C++ suite `cpp/core/tests/subscriber_identity_test.cpp`
(`test_conformance_vectors`) runs that sequence. The Rust and TypeScript `FIELD` decoders read the
level back as index `0`, generation `1`, and apply the width and index rules.

```
1040240002000b007375627363726962657273010004000000000001000400010000000100010001
```
