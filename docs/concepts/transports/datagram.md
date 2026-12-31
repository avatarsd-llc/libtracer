# Datagram links

## In one paragraph

A datagram link sends each Tracer frame as exactly one UDP datagram. The datagram is the
boundary, so nothing is added in front of the frame, and nothing is reassembled: a frame either
fits one datagram or is refused by the receiver. A lost datagram is a lost frame, and the next
value replaces it, which is what a sensor stream on a LAN or an MCU on lwIP usually wants. Under
the Noise binding the same link encrypts each frame into one transport message, for 25 bytes of
overhead, after a two-message handshake.

## The picture

```{mermaid}
:caption: "Legend: green = vertex, blue = frame, grey dashed = not the library, vermillion = peer."
flowchart LR
    accTitle: A frame on a datagram link
    accDescr: The datagram link vertex sends the frame as one datagram through the UDP socket in one scatter-gather call. The peer's datagram link receives the datagram into one segment and delivers it as the frame.
    L("/net/udp/lan"):::vertex -->|"the frame, as one datagram"| S[UDP socket]:::notlib
    S ==>|UDP| R[[peer datagram link]]:::peer
    R -->|"one segment"| F[/"the frame"/]:::frame
```

## When you need it

- Low-latency values on a LAN, where a retransmitted old value is worse than a lost one.
- An MCU on lwIP, where a datagram link has no per-peer state and no stream buffers.
- An encrypted link without certificates: Noise with a pre-shared key, on the same socket.

For frames above one MTU, or where loss is not acceptable, use a
[stream link](stream.md).

## How it works

**One frame, one datagram.** `udp_transport_t::send` hands the frame to `sendmsg` as the
scatter-gather list it already is; a datagram the socket refuses is dropped and counted on
`dropped_tx`. The receiver's cap, `max_frame`, defaults to 1,472 bytes, one Ethernet MTU of
payload; a longer datagram is refused and counted on `malformed_rx`. The cap can be raised up
to 65,536 bytes, but a datagram above the path MTU then relies on IP fragmentation, which lwIP
does not reassemble by default.

**Receive.** Once the wait module reports the socket readable, the link draws one segment from its
receive memory and reads the datagram into it, so it holds none at rest. The segment is sized to the
smaller of its receive budget and one byte more than `max_frame`, so an oversized datagram is
seen as oversized and dropped rather than truncated. A datagram is delivered as one frame or not
at all.

**Under Noise.** The link runs the handshake of
[reference 23](../../reference/23-noise-link-binding.md) once per peer, then sends each frame as
one transport message: a type byte, a nonce, the ciphertext and a tag. Several frames are never
packed into one message, and a frame is never split.

## Cost

### Wire bytes

| frame bytes | UDP | UDP under Noise |
| ---: | ---: | ---: |
| 64 B | 0 B | 25 B |
| 1 KiB | 0 B | 25 B |
| 4 KiB | 0 B, past the default cap | 25 B, past the default cap |
| 16 KiB | 0 B, past the default cap | 25 B, past the default cap |

Above 1,472 bytes a frame needs a raised `max_frame` on the receiver and IP fragmentation on the
way; the library's overhead stays 0 or 25 bytes. The Noise handshake is one 58-byte and one
50-byte datagram per peer.

### Allocations

None per send on plain UDP: `sendmsg` takes a stack scatter-gather list. Under Noise each send
seals into one `frame + 25` block from the link's transmit memory. A gather of more than 16 entries
spills once, about 288 bytes (measured by `bench_transport_iov`). One segment per received
datagram, drawn from the link's receive memory.

### Latency

Not benched on this page. `bench_transports` and the UDP arm of `bench_compose_net` measure the
link; their figures are on the generated Performance page. `bench_noise_link` measures the Noise
link against the plain UDP link (request and reply, streaming, and a setup row for each of the
XXpsk3 and IKpsk2 handshakes) at 64 B to 64 KiB. It does not run
in the performance workflows, so this page quotes no figure from it.

### Flash and RAM per target

| Target | Flash | RAM per link |
| --- | --- | --- |
| NARROW | not in the required-modules node | not measured |
| MID | 2,360 B, plus the 11,650 B socket endpoint shared with TCP | not measured |
| WIDE | not measured | 232 B, nothing per peer |

The MID figures are the pinned `datagram (UDP)` and `socket endpoint (shared by UDP and TCP)`
rows of `tools/esp_size_gate.py`, linked into the ESP-IDF `full_node` image on an ESP32-C6.
The required-modules node of the NARROW gate has no graph runtime, so it carries no socket
link; the baremetal platform builds one on a Cortex-M0 (`cpp/platform/baremetal/README.md` has the
sizes). The WIDE figure is the `bench_conn_ram` pin; on its rope-heap
arm each datagram draws a 1,536 B receive segment, and the link holds none between datagrams.

## What the library does not do

- It does not fragment, reassemble, retransmit or reorder. A lost datagram is a lost frame.
- It keeps no stream state and no vertex per peer.
- It does not raise `max_frame` on its own to fit a large frame, and the sender does not check
  the receiver's cap.

## Pitfalls

- **Symptom:** large values never arrive and the receiver's `malformed_rx` rises. **Cause:**
  the frame exceeds its `max_frame`, 1,472 bytes by default. **Fix:** send smaller values, or
  use a stream link.
- **Symptom:** after raising `max_frame`, large frames vanish on an MCU. **Cause:** the
  datagram was fragmented, and lwIP does not reassemble by default. **Fix:** keep frames
  within the path MTU.
- **Symptom:** Noise datagrams are dropped and `malformed_rx` rises. **Cause:** the peers
  disagree on the pre-shared key or the binding version. **Fix:** provision both ends from one
  source.

## Where the rules live

**Normative source:** [v1 §1](../../spec/v1.md#1-scope) leaves plain UDP framing to its binding;
under Noise the datagram layout is
[reference 23 §3](../../reference/23-noise-link-binding.md#3-datagram-framing-and-the-size-bound).
The frames it carries are [v1 §3](../../spec/v1.md#3-wire-format).

**Exercised by:** `udp_test`, `noise_link_test`, `security_noise_test`.

Next concept: [Security](../security.md). Go deeper:
[reference 23](../../reference/23-noise-link-binding.md), then the
[transport module page](../../modules/transport.md), then [v1 §1](../../spec/v1.md#1-scope).
