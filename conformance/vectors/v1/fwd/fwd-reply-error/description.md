# fwd/fwd-reply-error

FWD{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/~o00000001000000000001, src=<empty>, 0x15{sensor, temp}, ERROR{ VALUE u16=0x0020 } } — the **failing reply write exactly as the terminus emits it**, on the route its success twin carries.

## The point this frame depicts

The same point as [`fwd/fwd-reply-result`](../fwd-reply-result/description.md): the terminus C of
`fwd/fwd-routed-two-mount`'s route, the instant it has put the reply on its link toward B. The one
difference in the depicted world: C has **no** `/sensor/temp`, so it answers `tr::path::not_found`.

```
client ◀── A ◀──(net/downlink/cli)── B ◀──(net/downlink/a)── C  [no /sensor/temp]
```

## The payload and the chain

- **Payload** ([RFC-0030](../../../../../docs/spec/rfcs/0030-host-api-walks-the-graph-reply-is-a-remote-write.md) §8.6): one top-level `ERROR`, 10 bytes, its first child the registered
  code `0x0020` (RFC-0002 §C). It is not wrapped in `STATUS`. The requester reads an `ERROR` at top
  level as the failure of its request, whatever the op.
- **`0x15` seed** (§8.7): a responder that cannot issue a PAIR for what it applied seeds the
  request's residual `dst` NAMEs, and an error always uses the NAMEs, so a refusal never discloses a
  slot. Here that is `sensor`, `temp`: the spelling C could not resolve, which is what lets the
  originator tell which address failed.
- **`src`** is empty: a reply requests no reply (§8.3).

## Byte breakdown

`0x0F FWD`, `opt.PL=1`, 107 bytes total. Paths are packed `[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation (RFC-0029 §4.1).

| Offset | Bytes | Meaning |
| --- | --- | --- |
| 0 | `0F 40 67 00` | FWD, PL=1, body length 103 |
| 4 | `01 00 01 00 01` | VALUE u8 `0x01` — `op = WRITE` |
| 9 | `06 00 40 00` | PATH `dst`, PL=0, body length 64 |
| 13 | `03 "net"` | B's mount run for its link to A, segment 1 |
| 17 | `08 "downlink"` | segment 2 (module) |
| 26 | `01 "a"` | segment 3 (connection name) |
| 28 | `03 "net"` | A's mount run for its link to the client, segment 1 |
| 32 | `08 "downlink"` | segment 2 (module) |
| 41 | `03 "cli"` | segment 3 (connection name) |
| 45 | `08 "reply-ep"` | the requester's reply endpoint |
| 54 | `16 "~o00000001000000000001"` | the requester's reply token (`~o`, epoch 1, slot 0, generation 1) |
| 77 | `06 00 00 00` | PATH `src`: the empty PATH (no reply wanted) |
| 81 | `15 00 0C 00` | PATH_REF_REVERSE (`0x15`), PL=0, body length 12 |
| 85 | `06 "sensor"` | the request's residual `dst`, NAME 1 (an error never issues a PAIR) |
| 92 | `04 "temp"` | NAME 2 |
| 97 | `08 40 06 00` | ERROR, PL=1, body length 6 |
| 101 | `01 00 02 00 20 00` | VALUE u16 LE `0x0020` — `tr::path::not_found` |

## What this vector does and does not gate

Per [HARNESS.md](../../../../HARNESS.md), the codec only. The refusal's bytes are bound in the C++ suite (HARNESS.md's
behavioural table); the Rust and TypeScript bindings gate the reply codec and the error-code read.

```
0f406700010001000106004000036e657408646f776e6c696e6b0161036e657408646f776e6c696e6b03636c69087265706c792d6570167e6f30303030303030313030303030303030303030310600000015000c000673656e736f720474656d7008400600010002002000
```
