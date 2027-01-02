# subscriber/append-returns-identity

FWD{ op=WRITE, dst=/~o00000001000000000001, src=<empty>, 0x15{<pair 2:0>}, VALUE{ u32 slot=0, u32 generation=1 } }:
the reply write a terminus sends to the append in `subscriber/append-idempotent`.

**Behavioural expectation** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §9.7 item 1, §8.6): a `WRITE` to `:subscribers[]` that installs
an edge answers a reply write whose payload is **one 8-byte `VALUE`**: the entry's `u32` slot
index, then its `u32` generation, little-endian (the same shape as a PAIR). Here that is slot `0`,
generation `1`, the first entry minted on the node. A duplicate append answers these same bytes. A
replace that installs an edge answers the same shape: the slot it named and the new generation. A
`WRITE` that installs nothing answers the empty `STATUS` instead.

The reply's `dst` is the request's `src` (the requester's token alone; the request arrived in one
hop, and the terminus's walk consumed its own door run), its `src` is empty, and its `0x15` child is
seeded with the PAIR of the vertex the append was applied to (§8.7), here `/sensor/temp` at slot 2,
generation 0.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 67 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 3F 00` | FWD, PL=1, body length 63 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 17 00` | PATH `dst`, PL=0, body length 23 |
| 13 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 36 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 40 | `15 00 0B 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 11 |
| 44 | `00 16 08 02 00 00 00 00 00 00 00` | PAIR 2:0 — `/sensor/temp`, the vertex the append was applied to |
| 55 | `01 00 08 00 00 00 00 00 01 00 00 00` | VALUE 8 bytes — entry identity: u32 slot `0`, u32 generation `1` |

The C++ suite `cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`) compares these
bytes with the reply its terminus sends. The Rust and TypeScript bindings decode the payload into
the entry identity (`subscriber_entry` / `decodeSubscriberEntry`).

```
0f403f00010001000106001700167e6f30303030303030313030303030303030303030310600000015000b000016080200000000000000010008000000000001000000
```
