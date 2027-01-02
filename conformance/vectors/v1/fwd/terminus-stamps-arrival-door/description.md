# fwd/terminus-stamps-arrival-door

FWD{ op=WRITE, dst=/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001, src=<empty>, 0x15{<pair 3:1>}, VALUE u32=1234 }: the reply write **as the terminus addresses it**, before its own walk consumes its door run.

## The rule this pins

[RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.4 and §18 Q1: every node that **receives** a `FWD`, the terminus included, stamps the
door it arrived through: a non-empty `src` gets the door's canonical NAME run prepended. The
terminus is no exception, so the reply's `dst` (the request's `src` as stamped at the terminus) starts
with the terminus's own door run. The terminus then sends the reply by walking `dst` from its own
root, the same walk every write takes (§8.3): the head is its own door, the walk consumes that run
and egresses there. RFC-0004 §B's terminus-reply asymmetry ("send unmodified over the arrival link")
is retired.

| | bytes |
| --- | --- |
| request `src` as it arrived at C | `/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` |
| request `src` after C stamps its door | `/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` |
| reply `dst`, as C addresses it (this vector) | `/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` |
| reply `dst` on C's link to B, after the walk consumed `net/downlink/b` | `/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001` = `fwd/fwd-reply-result` |

On the wire the reply's bytes do not grow: the terminus's door run never leaves the terminus (§8.4).
The equality is the behavioural claim: "stamp the arrival door, then walk `dst` from the root" and
"send over the arrival link" emit the same bytes.

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 119 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 73 00` | FWD, PL=1, body length 115 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 4F 00` | PATH `dst`, PL=0, body length 79 |
| 13 | `03 "net"` | C's own door run (its mount for its link to B), segment 1 |
| 17 | `08 "downlink"` | segment 2 (module) |
| 26 | `01 "b"` | segment 3 (connection name) |
| 28 | `03 "net"` | B's mount run for its link to A, segment 1 |
| 32 | `08 "downlink"` | segment 2 (module) |
| 41 | `01 "a"` | segment 3 (connection name) |
| 43 | `03 "net"` | A's mount run for its link to the client, segment 1 |
| 47 | `08 "downlink"` | segment 2 (module) |
| 56 | `03 "cli"` | segment 3 (connection name) |
| 60 | `08 "reply-ep"` | the requester's reply endpoint |
| 69 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 92 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 96 | `15 00 0B 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 11 |
| 100 | `00 16 08 03 00 00 00 01 00 00 00` | PAIR 3:1 — the served vertex (C's seed) |
| 111 | `01 00 04 00 D2 04 00 00` | VALUE u32 LE `1234` — the served value |

This vector is an address, not a frame any link carries. Per [HARNESS.md](../../../../HARNESS.md) it gates the codec only;
the equality with `fwd/fwd-reply-result` is bound in the C++ suite (HARNESS.md's behavioural table).

```
0f407300010001000106004f00036e657408646f776e6c696e6b0162036e657408646f776e6c696e6b0161036e657408646f776e6c696e6b03636c69087265706c792d6570167e6f30303030303030313030303030303030303030310600000015000b00001608030000000100000001000400d2040000
```
