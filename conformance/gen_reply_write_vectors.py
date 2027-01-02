#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Writes the reply-write conformance vectors of RFC-0030 §15.2 (#1946).

Each case gets `input.bin`, `expected.json` and `description.md`. The bytes are built here
from the TLV grammar (reference/01, RFC-0004 §B, RFC-0018 packed paths, RFC-0029 §4.1 PAIR
elements), and every description's byte table and hex dump is produced from the same bytes,
so the three files cannot disagree. Stdlib only. Run: `python3 -I gen_reply_write_vectors.py`.

A case may carry a top-level `"answer"` in its manifest: the frame a conformant terminus
emits in response to `input.bin` (`"frames": 1` with its `hex`), or `"frames": 0` when it
emits none. Only behavioural host tests read it (HARNESS.md §The answer key).
"""
from __future__ import annotations

import json
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
V1 = HERE / "vectors" / "v1"

RFC = "../../../../../docs/spec/rfcs"
RFC30 = f"[RFC-0030]({RFC}/0030-host-api-walks-the-graph-reply-is-a-remote-write.md)"
RFC21 = f"[RFC-0021]({RFC}/0021-wire-subscriber-target-frame-of-reference.md)"
RFC29 = f"[RFC-0029]({RFC}/0029-one-path-primitive.md)"
HARNESS = "[HARNESS.md](../../../../HARNESS.md)"

# The illustrative reply token: `~o` + epoch 1 (8 hex) + slot 0 (4 hex) + generation 1 (8 hex).
TOKEN = "~o" + "00000001" + "0000" + "00000001"
assert len(TOKEN) == 22

OP = {0: "READ", 1: "WRITE", 2: "0x02 (retired AWAIT)", 3: "0x03 (retired REPLY)"}
ERR = {0x0020: "tr::path::not_found", 0x0030: "tr::schema::type_mismatch"}


# --------------------------------------------------------------------------------- builders
class Node:
    """Bytes plus the annotated rows that describe them (offsets relative to the node)."""

    def __init__(self, data: bytes, rows: list[tuple[int, bytes | str, str]]):
        self.data = data
        self.rows = rows


def hdr(t: int, opt: int, n: int) -> bytes:
    return bytes([t, opt]) + struct.pack("<H", n)


def spaced(b: bytes) -> str:
    return " ".join(f"{x:02X}" for x in b)


def value(b: bytes, what: str) -> Node:
    return Node(hdr(0x01, 0, len(b)) + b, [(0, hdr(0x01, 0, len(b)) + b, what)])


def elem(e) -> tuple[bytes, str]:
    if isinstance(e, tuple):  # ("pair", index, generation)
        _, i, g = e
        return b"\x00\x16\x08" + struct.pack("<II", i, g), f"PAIR {i}:{g}"
    raw = e.encode()
    return bytes([len(raw)]) + raw, f'`{len(raw):02X} "{e}"`'


def packed(t: int, label: str, elems: list, notes: list[str]) -> Node:
    body = b""
    rows = []
    for e, note in zip(elems, notes):
        eb, shown = elem(e)
        rows.append((4 + len(body), eb if isinstance(e, tuple) else shown, note))
        body += eb
    h = hdr(t, 0, len(body))
    kind = "PATH" if t == 0x06 else "PATH_REF_REVERSE (`0x15`)"
    head = f"{kind} {label}, PL=0, body length {len(body)}" if label else f"{kind}, PL=0, body length {len(body)}"
    if not elems:
        head = f"{kind} {label}: the empty PATH (no reply wanted)"
    return Node(h + body, [(0, h, head)] + rows)


def structured(t: int, name: str, children: list[Node], what: str = "") -> Node:
    body = b"".join(c.data for c in children)
    h = hdr(t, 0x40, len(body))
    rows = [(0, h, f"{name}, PL=1, body length {len(body)}" + (f" — {what}" if what else ""))]
    at = 4
    for c in children:
        rows += [(at + o, b, m) for o, b, m in c.rows]
        at += len(c.data)
    return Node(h + body, rows)


def error(code: int, extra: list[Node] | None = None) -> Node:
    return structured(0x08, "ERROR", [value(struct.pack("<H", code), f"VALUE u16 LE `0x{code:04X}` — `{ERR[code]}`")] + (extra or []))


def description_tlv(text: str) -> Node:
    raw = text.encode()
    return Node(hdr(0x03, 0, len(raw)) + raw, [(0, hdr(0x03, 0, len(raw)), f"DESCRIPTION, length {len(raw)}: `'{text}'`")])


def op(code: int) -> Node:
    return value(bytes([code]), f"VALUE u8 `0x{code:02X}` — `op = {OP[code]}`")


def fwd(children: list[Node]) -> Node:
    return structured(0x0F, "FWD", children)


def segs_notes(segs: list, notes: dict[int, str] | None = None, default: str = "") -> list[str]:
    notes = notes or {}
    return [notes.get(i, default) for i in range(len(segs))]


def path(label: str, segs: list, notes: list[str]) -> Node:
    return packed(0x06, label, segs, notes)


def rev(segs: list, notes: list[str]) -> Node:
    return packed(0x15, "", segs, notes)


def token_note() -> str:
    return "the requester's reply token (`~o`, epoch 1, slot 0, generation 1)"


EMPTY_SRC = lambda: path("`src`", [], [])  # noqa: E731
U32_1234 = lambda: value(struct.pack("<I", 1234), "VALUE u32 LE `1234` — the served value")  # noqa: E731
IDENTITY = lambda: value(struct.pack("<II", 0, 1), "VALUE 8 bytes — entry identity: u32 slot `0`, u32 generation `1`")  # noqa: E731
FIELD_APPEND = Node(
    bytes.fromhex("1040140002000B007375627363726962657273010001000" "1"),
    [(0, bytes.fromhex("10401400"), "FIELD `:subscribers[]`, PL=1, body length 20 (NAME `subscribers`, VALUE index_mode `0x01` ELEMENT append)")],
)
SUBSCRIBER_EMPTY = Node(bytes.fromhex("04400000"), [(0, bytes.fromhex("04400000"), "SUBSCRIBER, PL=1, no children: no `PATH` (the writer is the target)")])
SUBSCRIBER_X = Node(bytes.fromhex("04400600060002000178"), [(0, bytes.fromhex("04400600060002000178"), "SUBSCRIBER{ PATH `/x` } — the target is the producer's vertex `/x`")])

ROUTE_B_A = ["net", "downlink", "a"]
ROUTE_A_CLI = ["net", "downlink", "cli"]
ROUTE_C_B = ["net", "downlink", "b"]
ROUTE_NOTES_TWO = {
    0: "B's mount run for its link to A, segment 1",
    1: "segment 2 (module)",
    2: "segment 3 (connection name)",
    3: "A's mount run for its link to the client, segment 1",
    4: "segment 2 (module)",
    5: "segment 3 (connection name)",
    6: "the requester's reply endpoint",
    7: token_note(),
}


def table(n: Node) -> str:
    out = ["| Offset | Bytes | Meaning |", "| --- | --- | --- |"]
    for off, b, m in n.rows:
        shown = f"`{spaced(b)}`" if isinstance(b, bytes) else b
        out.append(f"| {off} | {shown} | {m} |")
    return "\n".join(out)


# ------------------------------------------------------------------------------------ cases
CASES: list[dict] = []


def case(cat: str, name: str, node: Node, meaning: str, note: str, body: str, *, malformed: bool = False,
         answer: Node | None = None, answer_meaning: str = "", no_answer: str = "", extra: dict | None = None,
         binfile: str = "input.bin") -> None:
    CASES.append(dict(cat=cat, name=name, node=node, meaning=meaning, note=note, body=body, malformed=malformed,
                      answer=answer, answer_meaning=answer_meaning, no_answer=no_answer, extra=extra or {}))


def reply(dst: list, dst_notes: list[str], payload: Node, chain: list, chain_notes: list[str]) -> Node:
    # The reverse child before the payload, as the reference terminus spells it: a child is told
    # by its type, never by its place, and there it rides the reply's head segment.
    return fwd([op(1), path("`dst`", dst, dst_notes), EMPTY_SRC(), rev(chain, chain_notes), payload])


TWO_MOUNT_DST = ROUTE_B_A + ROUTE_A_CLI + ["reply-ep", TOKEN]
TWO_MOUNT_NOTES = segs_notes(TWO_MOUNT_DST, ROUTE_NOTES_TWO)

REPLY_SHAPE = (
    "`FWD{ op=WRITE, dst=<the request's src as stamped at the terminus>, src=<empty PATH>, "
    "PATH_REF_REVERSE(0x15){ responder element }, <payload> }`"
)

# fwd/fwd-reply-result --------------------------------------------------------------------
n = reply(TWO_MOUNT_DST, TWO_MOUNT_NOTES, U32_1234(), [("pair", 3, 1)], ["PAIR 3:1 — the served vertex `/sensor/temp` at C (the responder's seed)"])
case("fwd", "fwd-reply-result", n,
     f"FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{<pair 3:1>}}, VALUE u32=1234 }} — the success reply write exactly as the terminus C puts it on its link toward B: dst = the request's src as stamped on arrival at C, with C's own door run consumed by its walk; src empty; the 0x15 child seeded with the PAIR of the served vertex (RFC-0030 §8.3, §8.4, §8.7).",
     "Re-authored 2026-12 (#1946, RFC-0030 §15.2): was FWD{op=REPLY, ..., src=<pair 3:1>, kind=RESULT, VALUE}. The route is unchanged; the originator's reply endpoint segment is now its token, the PAIR moved from src to the 0x15 child, and the kind child is gone.",
     f"""FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{<pair 3:1>}}, VALUE u32=1234 }} — the **successful reply exactly as the terminus emits it**: a reply write ({RFC30} §8.3), not a fourth opcode.

## The point this frame depicts

The terminus C of `fwd/fwd-routed-two-mount`'s route, the instant it has served a `READ` of
`/sensor/temp` and put the reply on its link back toward B, before any forwarder has consumed a
mount run from it. `fwd/fwd-reply-error` depicts the same point of the same route on the error side.

```
client ◀── A ◀──(net/downlink/cli)── B ◀──(net/downlink/a)── C  [/sensor/temp]
                                                             │
                                                             └── this vector: the frame C emits
```

The requester seeded `src` with its reply path, its reply endpoint `/reply-ep` followed by its token (`/reply-ep/{TOKEN}`, §8.2), the `src` `fwd/fwd-routed-two-mount` carries. A and B each
prepended their arrival door's NAME run (§8.4 rule 1), and C, a receiver like any other, prepended its
own (`net/downlink/b`, `fwd/terminus-stamps-arrival-door`). C answers with one reply write:

| | request, as stamped at C | reply, as C emits it |
| --- | --- | --- |
| `op` | `READ` | `WRITE` |
| `dst` | `/sensor/temp` | `/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` |
| `src` | `/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` | empty |
| payload | — | the value TLV (§8.6) |
| `0x15` | — | `<pair 3:1>`, the served vertex (§8.7) |

C walks the reply's `dst` from its own root: the head is its own door run, which the walk consumes,
so the frame on C's link starts at B's run. On the wire the `dst` equals the `REPLY` `dst` this
vector carried before, apart from the token (§8.4). There is no `kind` child: the requester reads an
`ERROR` at top level as a failure and anything else as the result of the op it recorded (§8.6).

## How it gets home

| Hop | Node | Registry match | `dst` after | `0x15` after |
| --- | --- | --- | --- | --- |
| — | C emits | its own door run (consumed) | `/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` | `<pair 3:1>` |
| 1 | B | `net/downlink/a` | `/net/downlink/cli/reply-ep/{TOKEN}` | `<B's element for its door to C><pair 3:1>` |
| 2 | A | `net/downlink/cli` | `/reply-ep/{TOKEN}` | `<A's element for its door to B><B's …><pair 3:1>` |
| — | client | `{TOKEN}` is a reply token at its reply endpoint | (a reply write, matched by token, §9.2) | the client prepends its own door element and learns the chain |

Every hop stamps opcode-agnostically: the reply's `src` is empty and stays empty (§8.5), and its
`0x15` child grows by one element per receiving node (§8.4 rule 2). The chain the client ends with
is `fwd/reply-0x15-forward-chain`.

## Byte breakdown

{{table}}

## What this vector does and does not gate

Per {HARNESS}, a vector gates the **codec** only. The stamping, the walk and the homeward descent
are behavioural claims bound in the C++ suite (HARNESS.md's behavioural table): the terminus's reply
is pinned byte-exactly against the production router.

```
{{hex}}
```
""")

# fwd/fwd-reply-error ---------------------------------------------------------------------
n = reply(TWO_MOUNT_DST, TWO_MOUNT_NOTES, error(0x0020), ["sensor", "temp"],
          ["the request's residual `dst`, NAME 1 (an error never issues a PAIR)", "NAME 2"])
case("fwd", "fwd-reply-error", n,
     f"FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, ERROR{{ VALUE u16=0x0020 tr::path::not_found }} }} — the failing reply write on the identical route fwd-reply-result carries: a top-level ERROR payload, not wrapped in STATUS, and the 0x15 child seeded with the request's residual dst NAMEs (RFC-0030 §8.6, §8.7).",
     "Re-authored 2026-12 (#1946, RFC-0030 §15.2): was FWD{op=REPLY, ..., src=/sensor/temp, kind=ERROR, STATUS{ERROR}}. The refused spelling moved from src to the 0x15 child; the ERROR is top level.",
     f"""FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, ERROR{{ VALUE u16=0x0020 }} }} — the **failing reply write exactly as the terminus emits it**, on the route its success twin carries.

## The point this frame depicts

The same point as [`fwd/fwd-reply-result`](../fwd-reply-result/description.md): the terminus C of
`fwd/fwd-routed-two-mount`'s route, the instant it has put the reply on its link toward B. The one
difference in the depicted world: C has **no** `/sensor/temp`, so it answers `tr::path::not_found`.

```
client ◀── A ◀──(net/downlink/cli)── B ◀──(net/downlink/a)── C  [no /sensor/temp]
```

## The payload and the chain

- **Payload** ({RFC30} §8.6): one top-level `ERROR`, 10 bytes, its first child the registered
  code `0x0020` (RFC-0002 §C). It is not wrapped in `STATUS`. The requester reads an `ERROR` at top
  level as the failure of its request, whatever the op.
- **`0x15` seed** (§8.7): a responder that cannot issue a PAIR for what it applied seeds the
  request's residual `dst` NAMEs, and an error always uses the NAMEs, so a refusal never discloses a
  slot. Here that is `sensor`, `temp`: the spelling C could not resolve, which is what lets the
  originator tell which address failed.
- **`src`** is empty: a reply requests no reply (§8.3).

## Byte breakdown

{{table}}

## What this vector does and does not gate

Per {HARNESS}, the codec only. The refusal's bytes are bound in the C++ suite (HARNESS.md's
behavioural table); the Rust and TypeScript bindings gate the reply codec and the error-code read.

```
{{hex}}
```
""")

# fwd/fwd-reply-error-with-description ---------------------------------------------------
n = reply(TWO_MOUNT_DST, TWO_MOUNT_NOTES, error(0x0020, [description_tlv("no such vertex")]), ["sensor", "temp"],
          ["the request's residual `dst`, NAME 1", "NAME 2"])
case("fwd", "fwd-reply-error-with-description", n,
     f"FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, ERROR{{ VALUE u16=0x0020, DESCRIPTION 'no such vertex' }} }} — fwd-reply-error with optional detail after the identity: the reader's code is the ERROR's FIRST child, and the DESCRIPTION after it changes nothing.",
     "Replaces fwd-reply-error-after-description (#1946): the reply's error is a top-level ERROR now, not a STATUS child, so the old rule (the first ERROR child of the STATUS at any position) has no frame left to apply to. The rule that remains is RFC-0002 §C's: the identity is the ERROR's first child, and later children are detail.",
     f"""FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, ERROR{{ VALUE u16=0x0020, DESCRIPTION 'no such vertex' }} }}: the `fwd/fwd-reply-error` frame with a `DESCRIPTION` after the identity.

## The rule this pins

RFC-0002 §C and reference/05 §`0x08`: an `ERROR`'s **first child is the identity**, selected by its
type (`VALUE` for a registered code, `NAME` for the string form); later children are optional
detail. A reader of a reply write ({RFC30} §8.6) takes the code from child 0 and ignores the
detail: here it reads `0x0020` (`tr::path::not_found`) and treats the `DESCRIPTION` as text only.
A reader that takes the last child, or requires exactly one child, loses the identity.

Emitters stay canonical: the reference terminus sends the code-only `ERROR` of `fwd/fwd-reply-error`.
This vector is what a reader must **accept**, not a licence to emit detail.

## Provenance

This replaces `fwd/fwd-reply-error-after-description`, which put a `DESCRIPTION` before the `ERROR`
inside a `STATUS` payload. A reply's error is no longer a `STATUS` child (§8.6), so that rule has
nothing left to apply to.

## Byte breakdown

{{table}}

Per {HARNESS}, the codec only; the reader rule is bound in the Rust and TypeScript suites.

```
{{hex}}
```
""")

# fwd/reply-error-wrapped-not-an-error --------------------------------------------------
status_err = structured(0x09, "STATUS", [error(0x0020)], "the old wrapped spelling")
n = reply(TWO_MOUNT_DST, TWO_MOUNT_NOTES, status_err, ["sensor", "temp"], ["the request's residual `dst`, NAME 1", "NAME 2"])
case("fwd", "reply-error-wrapped-not-an-error", n,
     f"FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, STATUS{{ ERROR{{ VALUE u16=0x0020 }} }} }} — fwd-reply-error with its ERROR wrapped in a STATUS, the pre-RFC-0030 spelling: not an error. To a recorded WRITE it is not a well-formed result (dropped, counted reply_unmatched); to a recorded READ it is the value read.",
     "Replaces reply-error-bare-ignored (#1946). That vector pinned that a BARE ERROR was not a reply error; RFC-0030 §8.6 made the bare ERROR the one error spelling, so the rule inverted and this is its other half.",
     f"""FWD{{ op=WRITE, dst=/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, STATUS{{ ERROR{{ VALUE u16=0x0020 }} }} }}: the `fwd/fwd-reply-error` frame with its `ERROR` inside a `STATUS`.

## The rule this pins

{RFC30} §8.6: the one error spelling of a reply write is a **top-level** `ERROR`. The requester
reads the payload against the op its own pending record holds (§9.2 condition 3):

- to a recorded `WRITE`, the result is the empty `STATUS` or an 8-byte identity `VALUE`; a
  non-empty `STATUS` is neither, so the reply does not match, changes nothing and is counted
  `reply_unmatched`;
- to a recorded `READ`, any one TLV is the value read, so this `STATUS` is the result, not a
  failure.

In neither case does a reader surface `0x0020` as the request's error. The codec round-trips the
bytes; the refusal is the reader's. Emitters never produce it.

## Provenance

This replaces `fwd/reply-error-bare-ignored`, which pinned the opposite half of the old rule
(RFC-0004 erratum 2026-10-08: a bare `ERROR` was not a reply error). Under RFC-0030 the bare
`ERROR` is the canonical form (`fwd/fwd-reply-error`) and the wrapped one is the odd spelling out.

## Byte breakdown

{{table}}

Per {HARNESS}, the codec only. The reader rule is bound in the C++ matching tests and in the Rust
and TypeScript reply readers.

```
{{hex}}
```
""")

# fwd/reply-0x15-forward-chain-pair / -name ----------------------------------------------
for arm, first, first_note, nm in (
    ("pair", [("pair", 7, 1)], ["PAIR 7:1 — the hop's element: its connection vertex for the link the reply arrived on"], "PAIR"),
    ("name", ["net", "uplink", "b"], ["the hop's NAME run for that link, segment 1", "segment 2 (module)", "segment 3 (connection name)"], "NAME run"),
):
    n = reply([TOKEN], [token_note()], U32_1234(), first + [("pair", 3, 1)], first_note + ["PAIR 3:1 — the responder's seed, relayed as it arrived"])
    chain = "<pair 7:1><pair 3:1>" if arm == "pair" else "net/uplink/b<pair 3:1>"
    why = ("the PAIR of the connection vertex the reply arrived on (7:1)" if arm == "pair" else
           "its NAME run `net/uplink/b`, because it can issue no PAIR for that link (its connection vertex retired under it)")
    other = "name" if arm == "pair" else "pair"
    case("fwd", f"reply-0x15-forward-chain-{arm}", n,
         f"FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{{chain}}}, VALUE u32=1234 }} — a reply write as a relaying hop forwards it: dst shrunk by the consumed mount run, src still empty, and the 0x15 child grown at its FRONT by the hop's element, {why}, ahead of the responder's seed (RFC-0030 §8.4 rule 2, §8.7).",
         f"{nm} arm; the twin reply-0x15-forward-chain-{other} differs only in the hop's element. Replaces reply-src-accumulates-forward-route-{arm} (#1946): the chain moved from the reply's src to its 0x15 child.",
         f"""FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{{chain}}}, VALUE u32=1234 }} — the **{nm} arm** of the forward-chain learning, as a relaying hop forwards a reply write.

## The rule this pins

{RFC30} §8.4 rule 2 and §8.7 (amending {RFC29} §6.2): every node that receives a frame carrying a
`0x15` child prepends its element for the door it arrived through: the door's PAIR when it can issue
one, its NAME run when it cannot, **never nothing**. On a reply write that chain is the way back to
the responder, which is the forward chain the requester learns. Here the hop prepends {why}.

The rule is opcode-agnostic: the hop does not know this `WRITE` is a reply. It stamps `src` by the
same rule, and an empty `src` stays empty (§8.5). The elements behind the hop's own are relayed as
they arrived. The twin [`reply-0x15-forward-chain-{other}`](../reply-0x15-forward-chain-{other}/description.md)
differs only in the hop's element; the full two-hop chain is `fwd/reply-0x15-forward-chain`.

## Provenance

This replaces `fwd/reply-src-accumulates-forward-route-{arm}`: the same elements, moved from the
reply's `src` into its `0x15` child (§8.7: "the bytes are equal, apart from the 4-byte `0x15`
header"), with the `kind` child gone and the reply endpoint segment now the requester's token.

## Byte breakdown

{{table}}

Per {HARNESS}, the codec only; the stamping is bound byte-exactly against the production router in
the C++ suite (HARNESS.md's behavioural table).

```
{{hex}}
```
""")

# fwd/reply-0x15-forward-chain ------------------------------------------------------------
n = reply(["reply-ep", TOKEN], ["the requester's reply endpoint", token_note()], U32_1234(), [("pair", 5, 1), ("pair", 7, 1), ("pair", 3, 1)],
          ["PAIR 5:1 — A's connection vertex for its link to B (prepended by A)",
           "PAIR 7:1 — B's connection vertex for its link to C (prepended by B)",
           "PAIR 3:1 — the served vertex at C (C's seed)"])
case("fwd", "reply-0x15-forward-chain", n,
     f"FWD{{ op=WRITE, dst=/reply-ep/{TOKEN}, src=<empty>, 0x15{{<pair 5:1><pair 7:1><pair 3:1>}}, VALUE u32=1234 }} — fwd-reply-result as it reaches the client over the two-mount route: dst consumed to the reply path, src still empty, and the 0x15 child holding one element per receiving node plus the responder's seed, head-first (RFC-0030 §8.7).",
     "The client then prepends its own element for the door the reply arrived through and, once the reply matches (§9.2), installs the whole chain in the path object's chain cache.",
     f"""FWD{{ op=WRITE, dst=/reply-ep/{TOKEN}, src=<empty>, 0x15{{<pair 5:1><pair 7:1><pair 3:1>}}, VALUE u32=1234 }} — the **forward chain a reply write carries home**.

## The point this frame depicts

[`fwd/fwd-reply-result`](../fwd-reply-result/description.md) after both hops have relayed it, as A
puts it on its link to the client:

```
client ◀──(A: 5:1)── A ◀──(B: 7:1)── B ◀──────── C  [/sensor/temp = 3:1]
   │
   └── this vector: the frame the client receives
```

| Node | Receives over | Prepends to `0x15` ({RFC30} §8.4 rule 2) | `dst` it forwards |
| --- | --- | --- | --- |
| C | — (responder) | seeds `<pair 3:1>`, the vertex it served (§8.7) | `/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` |
| B | its link to C | `<pair 7:1>` | `/net/downlink/cli/reply-ep/{TOKEN}` |
| A | its link to B | `<pair 5:1>` | `/reply-ep/{TOKEN}` |
| client | its link to A | its own element for that door | (reply endpoint) |

## The rule this pins

§8.7: at the reply endpoint the `0x15` child holds the **complete forward chain, head-first, from
the requester's root**, once the requester has prepended its own element for the door the reply
arrived through (the door the request left by). A **matched** reply installs it in the path object's
chain cache (§5.2); an unmatched one teaches nothing. Learning rides `0x15`, not `src`, which is
what lets every node stamp without knowing whether a `WRITE` is a reply (§8.4). The reply's `src`
stays empty across every hop (§8.5).

## Byte breakdown

{{table}}

Per {HARNESS}, the codec only; the chain learning is bound in the C++ suite (HARNESS.md's
behavioural table).

```
{{hex}}
```
""")

# fwd/pair-stale-generation-not-found -----------------------------------------------------
n = reply([TOKEN], [token_note()], error(0x0020), [("pair", 3, 1)], ["PAIR 3:1 — the refused element: the request's residual `dst`, echoed as it arrived"])
case("fwd", "pair-stale-generation-not-found", n,
     f"FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{<pair 3:1>}}, ERROR{{ VALUE u16=0x0020 }} }} - the reply write a node gives a PAIR it cannot validate (RFC-0029 6 step 2, 6.3): tr::path::not_found, nothing forwarded, nothing applied, nothing repaired.",
     "One answer for every way the deref fails: out of range, generation moved (the vertex was retired or its slot re-tenanted), saturated, or a placeholder. The refused element is echoed as the 0x15 seed: it is the request's residual dst, verbatim (RFC-0030 §8.7). Re-authored 2026-12 (#1946): was an op=REPLY frame echoing the pair in src.",
     f"""# fwd/pair-stale-generation-not-found

The answer a node gives a PAIR it **cannot validate** ({RFC29} §6 step 2, §6.3), as a reply write
({RFC30} §8.3):

## Byte breakdown

{{table}}

`tr::path::not_found` (`0x0020`), a top-level `ERROR` (§8.6) — nothing forwarded, nothing applied,
nothing repaired. The reply's `dst` is the request's `src` (the requester's token alone, the
request having arrived in one hop), its `src` is empty, and its `0x15` child is seeded with the
request's residual `dst` as it arrived: the refused PAIR, echoed verbatim. A refusal seeds what
the requester sent, never a PAIR of its own, so it discloses no slot (§8.7).

**One answer for every way the dereference fails**: the index is out of range, the generation
moved (the vertex was retired, or its slot re-tenanted), the generation saturated, or the slot
holds a placeholder. RFC-0024 §5.3's drop-never-mis-route and RFC-0027 §7.2's `NOT_FOUND` are one
rule here; a multi-element **forward** refusal answers too, rather than dropping silently.

The origin's recovery is the canonical string it still holds: it clears its cached chain and
re-sends the string, and the reply to that re-teaches the chain (§6.3). **One failed operation is
the entire cost** — no withdraw frame, no lease, no TTL, no repair.

## What this vector gates

The codec. That the production router answers a stale pair with exactly these bytes (modulo the
echoed pair's value, which is whichever the owner refused) is bound by
`cpp/core/tests/path_pair_test.cpp` — `vectors` and `refusals` (moved generation, out-of-range index,
stale hop element, saturated generation, retired vertex).

## Provenance

Re-authored for #1946 (RFC-0030 §15.2): this was `FWD{{op=REPLY, dst=/reply-ep, src=<pair 3:1>,
kind=ERROR, STATUS{{ERROR}}}}`. The echoed pair moved from `src` to the `0x15` child, the `ERROR`
is top level, and the reply endpoint segment is the requester's token.

```
{{hex}}
```
""", extra={"_no_title": True})

# fwd/op-await-retired --------------------------------------------------------------------
req = fwd([op(2), path("`dst`", ["sensor", "temp"], ["NAME 1", "NAME 2"]), path("`src`", [TOKEN], [token_note()])])
ans = reply([TOKEN], [token_note()], error(0x0030), ["sensor", "temp"], ["the request's residual `dst`, NAME 1", "NAME 2"])
case("fwd", "op-await-retired", req,
     f"FWD{{ op=0x02, dst=/sensor/temp, src=/{TOKEN} }} — the retired AWAIT opcode with a non-empty src. The terminus answers one reply write carrying ERROR{{tr::schema::type_mismatch}} (0x0030), so an old requester learns why; with an empty src it is dropped (RFC-0030 §10.1, §18 Q7).",
     "malformed_input: opcode 2 names no defined operation once AWAIT is retired, so the C++ legality pre-pass refuses it. Not a reject.bin case: the frame decodes, and a hop carries it on (it never reads op).",
     f"""FWD{{ op=0x02, dst=/sensor/temp, src=/{TOKEN} }}: the **retired `AWAIT` opcode**, sent by a requester that wants a reply.

## The rule this pins

{RFC30} §10.1 and §18 Q7: `AWAIT` (op `2`) is retired; the one-shot subscription replaces remote
await. A terminus that receives op `2`:

- with a **non-empty `src`** answers one reply write carrying `ERROR{{tr::schema::type_mismatch}}`
  (`0x0030`), so an old requester learns why (the manifest's `answer`);
- with an **empty `src`** drops it and emits no frame (§8.5).

A forwarding hop carries it on unchanged: hops never read `op` (§8.4).

## The request

{{table}}

## The answer

The reply write, as the terminus puts it on the link the request arrived on (its own door run
consumed by its walk):

{{answer_table}}

## Why this is an `input.bin` case

The frame decodes, and only a terminus refuses it. The manifest declares `"malformed_input": true`,
because op `2` is no longer a defined operation and the C++ legality pre-pass refuses it.

```
{{hex}}
```
""", malformed=True, answer=ans,
     answer_meaning=f"FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, ERROR{{ VALUE u16=0x0030 tr::schema::type_mismatch }} }}")

# fwd/op-reply-retired --------------------------------------------------------------------
old_reply = bytes.fromhex(
    "0F404E00010001000306002900036E657408646F776E6C696E6B0161036E657408646F776E6C696E6B03636C69"
    "087265706C792D657006000B000016080300000001000000010001000001000400D2040000")
n = Node(old_reply, [
    (0, old_reply[0:4], "FWD, PL=1, body length 78"),
    (4, old_reply[4:9], "VALUE u8 `0x03` — `op = 0x03 (retired REPLY)`"),
    (9, old_reply[9:13], "PATH `dst` = `/net/downlink/a/net/downlink/cli/reply-ep`, body length 41"),
    (54, old_reply[54:58], "PATH `src`, body length 11: PAIR 3:1"),
    (69, old_reply[69:74], "VALUE u8 `0x00` — the retired `kind = RESULT` child"),
    (74, old_reply[74:82], "VALUE u32 LE `1234`"),
])
case("fwd", "op-reply-retired", n,
     "FWD{ op=0x03, dst=/net/downlink/a/net/downlink/cli/reply-ep, src=<pair 3:1>, kind=RESULT, VALUE u32=1234 } — the retired REPLY opcode: the former fwd-reply-result bytes. Every receiving node drops it, emits no frame and counts it malformed_rx (RFC-0030 §10.1).",
     "malformed_input: opcode 3 names no defined operation once REPLY is retired. These are, byte for byte, the fwd-reply-result vector before #1946.",
     f"""FWD{{ op=0x03, dst=/net/downlink/a/net/downlink/cli/reply-ep, src=<pair 3:1>, kind=RESULT, VALUE u32=1234 }}: the **retired `REPLY` opcode**. These are exactly the bytes `fwd/fwd-reply-result` carried before #1946.

## The rule this pins

{RFC30} §10.1: `REPLY` (op `3`) is retired; a reply is a `WRITE` (§8.3). Any receiving node, hop or
terminus, that reads op `3` **drops** the frame, emits **no frame** in response (the manifest's
`"answer": {{"frames": 0}}`) and counts it as malformed (`malformed_rx`). Unlike a retired `AWAIT`,
it is never answered: a reply requests no reply, and answering one could loop between two nodes.

## Byte breakdown

{{table}}

## Why this is an `input.bin` case

The frame decodes. The manifest declares `"malformed_input": true`, because op `3` is no longer a
defined operation and the C++ legality pre-pass refuses it.

```
{{hex}}
```
""", malformed=True, no_answer="dropped at any receiving node, counted malformed_rx")

# fwd/empty-src-preserved-across-hop ------------------------------------------------------
n = fwd([op(1), path("`dst`", ["net", "uplink", "c", "sensor", "temp"],
                     ["B's mount (the next hop), segment 1", "segment 2 (module)", "segment 3 (connection name)", "residual, NAME 1", "residual, NAME 2"]),
         EMPTY_SRC(), U32_1234()])
case("fwd", "empty-src-preserved-across-hop", n,
     "FWD{ op=WRITE, dst=/net/uplink/c/sensor/temp, src=<empty>, VALUE u32=1234 } — an unacknowledged write as hop A forwards it: dst shrunk by A's mount run, src still EMPTY. A hop never grows an empty src, so the no-reply marker survives any number of hops and the terminus emits no frame (RFC-0030 §8.5).",
     "The origin frame was FWD{WRITE, dst=/net/uplink/b/net/uplink/c/sensor/temp, src=<empty>, ...}; a hop that stamped its door run here would turn the write into one that is acknowledged.",
     f"""FWD{{ op=WRITE, dst=/net/uplink/c/sensor/temp, src=<empty>, VALUE u32=1234 }}: an **unacknowledged write in flight**, one hop in.

## The rule this pins

{RFC30} §8.5 (folding #1502, amending RFC-0004 Amendment 2): a `FWD` whose `src` is the empty
`PATH` requests no reply, and a forwarding hop **MUST NOT grow an empty `src`** (§8.4 rule 1). The
marker therefore survives any number of hops, and the terminus applies the write and emits no
frame, on success, refusal and denial alike.

```
client ──▶ A ──(net/uplink/b)──▶ B ──(net/uplink/c)──▶ C  /sensor/temp
                                   │
                                   └── this vector: the frame A puts on its link to B
```

| Hop | Node | Registry match | `dst` after | `src` after |
| --- | --- | --- | --- | --- |
| origin | client | — | `/net/uplink/b/net/uplink/c/sensor/temp` | empty |
| 1 | A | `net/uplink/b` | **`/net/uplink/c/sensor/temp`** | **empty** |
| 2 | B | `net/uplink/c` | `/sensor/temp` | empty |
| — | C | terminus | applies, emits nothing | — |

Under the old rule a hop prepended its door run to every `src`, so a multi-hop empty `src` arrived
non-empty and drew a reply (RFC-0004 Amendment 2's single-hop scope boundary). §8.5 resolves that
boundary. The single-hop form is `fwd/fwd-write-unacknowledged`.

## Byte breakdown

{{table}}

Per {HARNESS}, the codec only; that the hop leaves `src` empty and the terminus emits nothing is
bound in the C++ suite (HARNESS.md's behavioural table).

```
{{hex}}
```
""")

# fwd/terminus-stamps-arrival-door --------------------------------------------------------
dst = ROUTE_C_B + ROUTE_B_A + ROUTE_A_CLI + ["reply-ep", TOKEN]
notes = ["C's own door run (its mount for its link to B), segment 1", "segment 2 (module)", "segment 3 (connection name)"] + \
    [ROUTE_NOTES_TWO[i] for i in range(8)]
n = reply(dst, notes, U32_1234(), [("pair", 3, 1)], ["PAIR 3:1 — the served vertex (C's seed)"])
case("fwd", "terminus-stamps-arrival-door", n,
     f"FWD{{ op=WRITE, dst=/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{<pair 3:1>}}, VALUE u32=1234 }} — the reply write as the terminus C addresses it from its own root: dst = the request's src after C stamped its own arrival door (net/downlink/b) like any receiver. C's walk consumes that run and egresses there, and the frame on the wire is fwd-reply-result byte for byte (RFC-0030 §8.3, §8.4).",
     "Not a frame on any link: the address the terminus's walk starts from. Strip the first three records and the frame is fwd/fwd-reply-result.",
     f"""FWD{{ op=WRITE, dst=/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}, src=<empty>, 0x15{{<pair 3:1>}}, VALUE u32=1234 }}: the reply write **as the terminus addresses it**, before its own walk consumes its door run.

## The rule this pins

{RFC30} §8.4 and §18 Q1: every node that **receives** a `FWD`, the terminus included, stamps the
door it arrived through: a non-empty `src` gets the door's canonical NAME run prepended. The
terminus is no exception, so the reply's `dst` (the request's `src` as stamped at the terminus) starts
with the terminus's own door run. The terminus then sends the reply by walking `dst` from its own
root, the same walk every write takes (§8.3): the head is its own door, the walk consumes that run
and egresses there. RFC-0004 §B's terminus-reply asymmetry ("send unmodified over the arrival link")
is retired.

| | bytes |
| --- | --- |
| request `src` as it arrived at C | `/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` |
| request `src` after C stamps its door | `/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` |
| reply `dst`, as C addresses it (this vector) | `/net/downlink/b/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` |
| reply `dst` on C's link to B, after the walk consumed `net/downlink/b` | `/net/downlink/a/net/downlink/cli/reply-ep/{TOKEN}` = `fwd/fwd-reply-result` |

On the wire the reply's bytes do not grow: the terminus's door run never leaves the terminus (§8.4).
The equality is the behavioural claim: "stamp the arrival door, then walk `dst` from the root" and
"send over the arrival link" emit the same bytes.

## Byte breakdown

{{table}}

This vector is an address, not a frame any link carries. Per {HARNESS} it gates the codec only;
the equality with `fwd/fwd-reply-result` is bound in the C++ suite (HARNESS.md's behavioural table).

```
{{hex}}
```
""")

# fwd/write-error-value-refused -----------------------------------------------------------
req = fwd([op(1), path("`dst`", ["sensor", "temp"], ["NAME 1", "NAME 2"]), path("`src`", [TOKEN], [token_note()]),
           error(0x0020)])
ans = reply([TOKEN], [token_note()], error(0x0030), ["sensor", "temp"], ["the request's residual `dst`, NAME 1", "NAME 2"])
case("fwd", "write-error-value-refused", req,
     f"FWD{{ op=WRITE, dst=/sensor/temp, src=/{TOKEN}, ERROR{{ VALUE u16=0x0020 }} }} — a data write (no FIELD) whose top-level payload is an ERROR, to a vertex, not a reply endpoint. Refused tr::schema::type_mismatch (0x0030): an ERROR is never a value (RFC-0030 §8.6).",
     "A legal frame: the refusal is the terminus's. The same payload on a write whose dst ends in a reply token at the node reading it is a reply write and is not refused.",
     f"""FWD{{ op=WRITE, dst=/sensor/temp, src=/{TOKEN}, ERROR{{ VALUE u16=0x0020 }} }}: a **data write of an `ERROR`**.

## The rule this pins

{RFC30} §8.6 (normative, new): a data write (a `WRITE` with no `FIELD`) whose top-level payload
TLV is `ERROR` (`0x08`) MUST be refused with `tr::schema::type_mismatch`, except when it is a reply
write, whose `dst` ends in a reply token at the node reading it. This is ADR-0010's closed error
boundary made a gate, and it is what lets a requester read a reply's outcome with no `kind` child:
an `ERROR` at top level is always a failure, never a value. `STATUS` stays writable as data
(RFC-0004 §D's keepalive and liveness writes). The vertex keeps its value.

## The request

{{table}}

## The answer

The reply write to the request's `src` (the manifest's `answer`):

{{answer_table}}

Per {HARNESS}, the codec only; the refusal and the reply-endpoint exception are bound in the C++
suite (HARNESS.md's behavioural table).

```
{{hex}}
```
""", answer=ans,
     answer_meaning=f"FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{sensor, temp}}, ERROR{{ VALUE u16=0x0030 tr::schema::type_mismatch }} }}")

# subscriber/append-returns-identity -------------------------------------------------------
n = reply([TOKEN], [token_note()], IDENTITY(), [("pair", 2, 0)], ["PAIR 2:0 — `/sensor/temp`, the vertex the append was applied to"])
case("subscriber", "append-returns-identity", n,
     f"FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{<pair 2:0>}}, VALUE{{ u32 slot=0, u32 generation=1 }} }} — the terminus's reply write to subscriber/append-idempotent: the new entry's identity",
     "RFC-0030 §9.7 item 1, §8.6; the bytes the C++ terminus emits (cpp/core/tests/subscriber_identity_test.cpp). Re-authored 2026-12 (#1946): was FWD{op=REPLY, dst=/x, src=<pair 2:0>, kind=RESULT, VALUE}.",
     f"""FWD{{ op=WRITE, dst=/{TOKEN}, src=<empty>, 0x15{{<pair 2:0>}}, VALUE{{ u32 slot=0, u32 generation=1 }} }}:
the reply write a terminus sends to the append in `subscriber/append-idempotent`.

**Behavioural expectation** ({RFC30} §9.7 item 1, §8.6): a `WRITE` to `:subscribers[]` that installs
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

{{table}}

The C++ suite `cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`) compares these
bytes with the reply its terminus sends. The Rust and TypeScript bindings decode the payload into
the entry identity (`subscriber_entry` / `decodeSubscriberEntry`).

```
{{hex}}
```
""")

# subscriber/append-idempotent -------------------------------------------------------------
n = fwd([op(1), path("`dst`", ["sensor", "temp"], ["NAME 1", "NAME 2"]), FIELD_APPEND, path("`src`", [TOKEN], [token_note()]), SUBSCRIBER_X])
case("subscriber", "append-idempotent", n,
     f"FWD{{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/{TOKEN}, SUBSCRIBER{{ target=/x }} }} — an append that, sent twice, installs one edge into the producer's vertex /x and answers the same entry both times",
     "RFC-0030 §9.7 item 2, as amended by RFC-0021 Amendment 3 rule 7; behaviour bound by the C++ suite (HARNESS.md). Re-authored 2026-12 (#1946): src was /x; a request that wants a reply now seeds its reply path, here the token alone.",
     f"""FWD{{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/{TOKEN}, SUBSCRIBER{{ target=/x }} }}: a
subscriber append, as a requester retries it after its reply was lost.

**Behavioural expectation** ({RFC30} §9.7 item 2, as amended by {RFC21} Amendment 3, rule 7): the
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

{{table}}

The codec harnesses check the round-trip. The behaviour is bound by the C++ suite
`cpp/core/tests/subscriber_identity_test.cpp` (`test_conformance_vectors`, `test_retry_is_idempotent`),
because neither binding has a graph.

```
{{hex}}
```
""")

# subscriber/append-composed-target-drops-token ------------------------------------------
src_segs = ["display", "temp", TOKEN]
req = fwd([op(1), path("`dst`", ["sensor", "temp"], ["NAME 1", "NAME 2"]), FIELD_APPEND,
           path("`src`", src_segs, ["the requester's delivery target, NAME 1", "NAME 2", token_note()]), SUBSCRIBER_EMPTY])
ans = reply(src_segs, ["the requester's delivery target, NAME 1", "NAME 2", token_note()], IDENTITY(), [("pair", 2, 0)],
            ["PAIR 2:0 — `/sensor/temp`, the vertex the append was applied to"])
case("subscriber", "append-composed-target-drops-token", req,
     f"FWD{{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/display/temp/{TOKEN}, SUBSCRIBER{{}} }}, arriving at the producer over link mem/a (door run net/mem/a): the composed target is the return address minus ONLY its last, reserved ~o segment, /net/mem/a/display/temp; the ack is a reply write to the full src, token included, carrying the 8-byte identity (RFC-0021 Amendment 4).",
     "Deliveries go to the stored target, never to the token; the ack goes to the token and matches there. Nothing but that one last ~o segment is ever stripped.",
     f"""FWD{{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/display/temp/{TOKEN}, SUBSCRIBER{{}} }}: a subscribe for the writer's own `/display/temp`, as it arrives at the producer over link `mem/a`.

## The rule this pins

{RFC21} Amendment 4, refining Amendment 2 rule 2: a `SUBSCRIBER` with no `PATH` names
the writer, and the producer composes the target from the request's return address (the arrival
door's run followed by the `src` as it arrived). When the return address's **last** segment matches
the reserved reply-token grammar (a NAME that begins `~o`, {RFC30} §9.1), the producer strips
**exactly that one segment**; nothing else is ever stripped.

| | bytes |
| --- | --- |
| `src` as it arrives | `/display/temp/{TOKEN}` |
| return address at the producer (door run `net/mem/a` stamped, §8.4) | `/net/mem/a/display/temp/{TOKEN}` |
| stored and listed target (`:subscribers[0]`) | **`/net/mem/a/display/temp`** |
| ack `dst`, as the producer addresses it | `/net/mem/a/display/temp/{TOKEN}` |
| ack `dst` on the link `mem/a` (the walk consumed the door run) | `/display/temp/{TOKEN}` |

The append's ack goes to the **full** `src`, token included, and the requester matches it by the
token (§9.2). Later deliveries go to the stripped target, `/display/temp` on the requester, and never
carry the token. A `:subscribers[0]` read lists the composed `PATH` `/net/mem/a/display/temp`.

## The request

{{table}}

## The answer

The ack (the manifest's `answer`): a reply write carrying the new entry's 8-byte identity (§9.7
item 1), slot 0, generation 1:

{{answer_table}}

Per {HARNESS}, the codec only; the composition, the strip and the ack are bound in the C++ suite
(HARNESS.md's behavioural table).

```
{{hex}}
```
""", answer=ans,
     answer_meaning=f"FWD{{ op=WRITE, dst=/display/temp/{TOKEN}, src=<empty>, 0x15{{<pair 2:0>}}, VALUE{{ u32 slot=0, u32 generation=1 }} }}",
     extra={"arrival_link": "mem/a", "arrival_door_run": ["net", "mem", "a"],
            "composed_target": ["net", "mem", "a", "display", "temp"]})


# path/segment-reserved-reply-token ------------------------------------------------------
# Written separately below: a bare PATH has the path/ manifest shape.


def write_fwd_case(c: dict) -> None:
    d = V1 / c["cat"] / c["name"]
    d.mkdir(parents=True, exist_ok=True)
    data = c["node"].data
    (d / "input.bin").write_bytes(data)
    man: dict = {"name": c["name"], "category": c["cat"], "hex": data.hex().upper(), "total_bytes": len(data)}
    if c["malformed"]:
        man["malformed_input"] = True
    man["decoded"] = {"type": "0x0F FWD", "structured": True, "meaning": c["meaning"], "note": c["note"]}
    for k, v in c["extra"].items():
        if not k.startswith("_"):
            man["decoded"][k] = v
    if c["answer"] is not None:
        man["answer"] = {"frames": 1, "hex": c["answer"].data.hex().upper(), "meaning": c["answer_meaning"]}
    elif c["no_answer"]:
        man["answer"] = {"frames": 0, "meaning": c["no_answer"]}
    (d / "expected.json").write_text(json.dumps(man, indent=2, ensure_ascii=False) + "\n")
    body = c["body"].replace("{table}", f"`0x0F FWD`, `opt.PL=1`, {len(data)} bytes total. Paths are packed "
                             "`[u8 len][utf8]` records (RFC-0018); a PAIR element is `00 16 08` + u32 index + u32 generation "
                             "(RFC-0029 §4.1).\n\n" + table(c["node"]))
    if c["answer"] is not None:
        body = body.replace("{answer_table}", f"{len(c['answer'].data)} bytes.\n\n" + table(c["answer"]))
    body = body.replace("{hex}", data.hex())
    title = "" if c["extra"].get("_no_title") else f"# {c['cat']}/{c['name']}\n\n"
    (d / "description.md").write_text(title + body.rstrip() + "\n")


def write_path_case() -> None:
    d = V1 / "path" / "segment-reserved-reply-token"
    d.mkdir(parents=True, exist_ok=True)
    body = bytes([7]) + b"display" + bytes([len(TOKEN)]) + TOKEN.encode()
    data = hdr(0x06, 0, len(body)) + body
    (d / "input.bin").write_bytes(data)
    man = {
        "name": "segment-reserved-reply-token", "category": "path", "hex": data.hex().upper(), "total_bytes": len(data),
        "decoded": {
            "type": "0x06 PATH",
            "opt": {"raw": "0x00", "PL": 0, "TS": 0, "CR": 0, "LL": 0, "CW": 0, "TF": 0, "reserved_bit7": 0, "reserved_bit0": 0},
            "length": len(body), "trailer": {"ts": None, "crc": None},
            "meaning": "codec-legal bytes whose second NAME is NOT a valid vertex segment: it begins with the reserved reply-token prefix ~o",
            "reserved_prefix": "~o",
            "packed_segments": ["display", TOKEN],
            "payload_hex": body.hex().upper(),
        },
    }
    (d / "expected.json").write_text(json.dumps(man, indent=2, ensure_ascii=False) + "\n")
    (d / "description.md").write_text(f"""# path/segment-reserved-reply-token

A structurally well-formed PATH whose second segment, `{TOKEN}`, begins with the two bytes `~o`:
the reserved reply-token prefix ({RFC30} §9.1; reference/03 §Reserved segment prefix). Outer:
type=0x06 PATH, opt=0x00 (PL MUST be 0 under the packed body of RFC-0018), length={len(body)}. Two
packed segment records: `07 "display"` (8 bytes), `16 "{TOKEN}"` (23 bytes). {len(data)} bytes total.

```
{spaced(data)}
```

This is a **codec-tier** vector: a packed path places no constraint on segment bytes, and a reply
path carries exactly this segment on the wire (`fwd/fwd-reply-result`), so every core MUST carry
these bytes across `decode`→`encode` bit-for-bit.

What the vector *pins* is the naming rule (its `expected.json` carries the prefix as
`reserved_prefix`): **any NAME segment that begins with `~o` is reserved** for the reply endpoint's
tokens. No vertex, field step, lasting name, session name or mount may take it, and minting
anything through it is refused. Each tier's **own** host suite must assert that its one segment
predicate (`graph::valid_segment` in C++, ADR-0073 §1) refuses this vector's `{TOKEN}` segment
and accepts the `display` control, as it does for `path/path-reserved-brackets`. The character
`~` alone is not reserved: `~x` and `a~o` stay valid segments. The binding tests are listed in
HARNESS.md's behavioural-vector table.
""")


# subscriber/duplicate-refreshes-way-back ---------------------------------------------------
src_segs = ["display", "temp", TOKEN]
req = fwd([op(1), path("`dst`", ["sensor", "temp"], ["NAME 1", "NAME 2"]), FIELD_APPEND,
           path("`src`", src_segs, ["the requester's delivery target, NAME 1", "NAME 2", token_note()]),
           SUBSCRIBER_EMPTY,
           rev([("pair", 4, 2), "display", "temp", TOKEN],
               ["PAIR 4:2 — the forwarding hop's element for the session the request came from, at its new generation",
                "the origin's `src`, NAME 1", "NAME 2", token_note()])])
ans = reply(src_segs, ["the requester's delivery target, NAME 1", "NAME 2", token_note()], IDENTITY(), [("pair", 2, 0)],
            ["PAIR 2:0 — `/sensor/temp`, the vertex the append was applied to"])
case("subscriber", "duplicate-refreshes-way-back", req,
     f"FWD{{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/display/temp/{TOKEN}, SUBSCRIBER{{}}, 0x15{{<pair 4:2>, display, temp, {TOKEN}}} }}: the same subscription as a live entry's, arriving with a new reverse chain. By the entry's own subject it refreshes the entry in place and answers the entry's identity (slot 0, generation 1); by another subject it is refused tr::access::denied and the entry is unchanged (RFC-0021 Amendment 5).",
     "The answer shown is the refresh's. Later deliveries take the new chain. The refusal has no bytes of its own beyond an ERROR reply; the subject is not on the wire, so the behaviour is bound by the C++ suite.",
     f"""FWD{{ op=WRITE, dst=/sensor/temp, FIELD :subscribers[], src=/display/temp/{TOKEN}, SUBSCRIBER{{}}, 0x15{{<pair 4:2>, display, temp, {TOKEN}}} }}: a subscribe for the writer's own `/display/temp`, relayed by a hop whose session to the writer came back under the same name.

## The rule this pins

{RFC21} Amendment 5, refining Amendment 3 rule 7: an append whose target and options equal a live
entry's, but whose way back differs (its reverse chain, return route or arrival link), refreshes the
entry's way back **in place**: the slot, the generation and the subject are kept, the refresh is
counted (`subscription_refreshes`), and the answer is the entry's identity, as for any duplicate.
It does so only when the append passes the gate a new entry would, and its subject is the entry's.
From another subject it is refused `tr::access::denied` and the entry keeps its old chain.
A node that judges no subject is open access, so any writer refreshes.

The live entry here was made by the same writer through the hop's earlier session, whose element
was `<pair 4:1>`. Before this amendment the duplicate answered the identity and kept `<pair 4:1>`,
which the hop refuses, so the writer's deliveries stopped.

The codec harnesses check the round-trip. The behaviour is bound by the C++ suite
`cpp/core/tests/edge_eviction_test.cpp` (`test_duplicate_refreshes_its_way_back`,
`test_reverse_mint_closes_the_disclosure`), because the subject is not on the wire.

```
{{hex}}
```
""", answer=ans, answer_meaning=f"FWD{{ op=WRITE, dst=/display/temp/{TOKEN}, src=<empty>, 0x15{{<pair 2:0>}}, VALUE{{ u32 slot=0, u32 generation=1 }} }}")


def main() -> int:
    for c in CASES:
        write_fwd_case(c)
    write_path_case()
    print(f"wrote {len(CASES) + 1} vectors")
    return 0


if __name__ == "__main__":
    sys.exit(main())
