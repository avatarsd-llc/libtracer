# can — the header-elided CAN stack

> **Status**: descriptive. It documents the reference C++ implementation; v1 wins on the wire.
> **Audience**: anyone running the CAN stack, or writing a CAN driver for it.

```{admonition} In one paragraph
:class: tip
CAN gets a whole layer of its own because the bus is too narrow for a TLV header:
classic CAN carries eight data bytes per frame. libtracer elides the header
instead of shrinking it — **the 29-bit extended CAN ID *is* the address** — so a
data frame on the bus is payload and nothing else. A dynamic identity↔path map
inside the transport self-establishes through in-band `advertise` frames, a
splitter cuts one logical payload into id-matched frame windows with no copy, and
a reassembler copies the windows back into one segment on the far side.
```

## What it does

The narrative — why the header is elided, how a map forms and heals with no
gateway role, and what the bus looks like end to end — is
[reference §CAN transport](../reference/14-can-transport.md). This page is the
C++ surface, layer by layer.

**The ID codec** (`tr::net::can`) is pure and host-testable: it knows nothing
about sockets. A 29-bit extended identifier is a structured field — protocol
version, node, endpoint, and a per-group id — and `encode_can_id` /
`decode_can_id` / `slice_can_id` are the only places that layout exists. Because
it is pure, every ID edge case is testable without a bus.

**The advertise codec** (also `tr::net::can`) is the in-band control stream that
makes the map self-establishing. An `advertise_t` announces "this node, this
endpoint, this path"; the lean id-matched data frames that follow carry only
bytes. Endpoint slot `0` is reserved for the advertise stream, data groups start
at the next slot, and a peer that has been silent past the liveness window leaves
the enumeration on its own — there is no orchestrator to tell it to.

**The splitter** (`tr::net::can::can_frame_count` / `can_frame_at`, in
`can_framing.hpp`) is transport framing, so it lives in the net plane beside the ID
codec (#1725 moved it out of the view layer). It cuts a view into per-frame windows, each a
subview over the same segment, never a memcpy. It is a pair of free functions, not an object — a window
is a pure function of the payload length, the mode and the index, so there is no
table to hold and nothing to allocate. `can_frame_mode_t` selects the classic 8-byte or CAN-FD 64-byte data
field, and `can_fd_dlc_round_up` handles CAN-FD's non-contiguous length ladder.
The transport does not call the splitter on its send path: it cuts the same windows with one
cursor over the caller's spans, so a window may straddle two of them (#2679). The splitter is
the contiguous definition the tests hold that cut to.

**The reassembler** (`tr::net::can_reassembly_t`) is the far side: `(origin,
timestamp) + index` places each slice in one segment of the advertised total, drawn
from the link's receive backend when the advertise admits the group — libtracer's own
address-shift slicing, not ISO-TP. Its structure comes from an injected
`block_source_t` and its group count is bounded by configuration, so exhaustion on a
constrained node is a bounded, counted drop (evict-oldest, or a refused admission),
never an allocation failure. Admission is also bounded in bytes per link: a message over
`max_message` or a segment past `rx_inflight_bytes` (compile-time defaults
`config_t::kCanMaxMessageBytes` and `config_t::kCanRxInflightBytes`) is refused and counted,
and a full budget never evicts an open group. The defaults — the process net sub-pool, no
group-count cap — are what a host gets unless it says otherwise. The in-band spelling of those bounds — the
`can`-private `max_groups` / `max_pending` / `rx_ttl_ms` keys a `:children[]`
creation SPEC carries, alongside the bus identity `ifname` / `node` — is
[connection config](connection-config.md).

**The binding** (`tr::net::can_transport_t`) joins all of that to a real bus
through the `can_link_t` seam. `socketcan_link_t` is the production Linux
implementation, a `PF_CAN` raw socket with a receive thread. A different platform
implements the same seam — and inherits the same admission rule, because the rule
lives at the seam rather than in each port: `can_rx_admissible` (29-bit data frames
only; remote-request, 11-bit standard and error frames are not traffic) and
`can_tx_admissible` (a declared length must fit the mode's data field). A port
decodes those flags from its own driver's representation, but does not get to reach
its own verdict.

The seam is **two-phase** (#1186): constructing a link opens it, and a separate
`start()` is what begins reading — called after `on_receive`, so a link never reads a
frame it has no sink for. `transport_can` drives both phases for the link it owns, so
this is invisible to a caller that hands its link to the transport.

**The TX pool** (`tr::net::can_tx_pool_t`) exists for *asynchronous* links only.
A synchronous link needs none of it — the kernel copies the frame inside the
write call. A driver that queues the frame *pointer* and formats the buffer later,
possibly from a transmit-done interrupt, must keep the descriptor and payload
alive until completion; handing such a driver the writer's stack storage is a
use-after-free with interrupt-context corruption. The pool is the storage the
link owns instead: fixed capacity chosen at construction, non-blocking acquire,
lock-free release. Deliberately mechanism-only — what to do when it is *full*
(bounded backpressure, a counted drop) belongs to the owning link, which pairs it
with its platform's blocking primitive.

## Pitfalls

- **An advertise is not a handshake.** Nothing acknowledges it and nothing
  depends on having seen one before sending; a receiver that has not yet learned
  a mapping simply cannot attribute those frames yet, and learns on the next
  advertise.
- **Endpoint `0` is reserved.** Data groups begin at the first data endpoint;
  allocating group traffic to slot 0 collides with the control stream.
- **CAN-FD lengths are a ladder, not a range.** 8/12/16/20/24/32/48/64 — a
  payload that does not land on a rung is padded up, and the padding is on the
  wire.
- **The TX pool is per-link, not per-transport.** Sizing it is a property of how
  deep the driver's queue is, not of how many paths the node publishes.

## API reference

### The ID and advertise codecs

```{doxygenstruct} tr::net::can::can_id_fields_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::can::encode_can_id
:project: libtracer
```

```{doxygenfunction} tr::net::can::decode_can_id
:project: libtracer
```

```{doxygenfunction} tr::net::can::slice_can_id
:project: libtracer
```

```{doxygenstruct} tr::net::can::advertise_t
:project: libtracer
:members:
```

```{doxygenvariable} tr::net::can::kAdvertiseMagic
:project: libtracer
```

```{doxygenvariable} tr::net::can::kAdvertiseFormatVersion
:project: libtracer
```

```{doxygenvariable} tr::net::can::kAdvertiseHeaderSize
:project: libtracer
```

```{doxygenvariable} tr::net::can::kAdvertiseFlagGroup
:project: libtracer
```

```{doxygenvariable} tr::net::can::kAdvertiseMaxPathLen
:project: libtracer
```

```{doxygenvariable} tr::net::can::kCanBroadcastNode
:project: libtracer
```

```{doxygenvariable} tr::net::can::kEndpointMax
:project: libtracer
```

```{doxygenfunction} tr::net::can::encode_advertise_header
:project: libtracer
```

```{doxygenfunction} tr::net::can::decode_advertise
:project: libtracer
```

```{doxygenfunction} tr::net::can::advertise_prefix_plausible
:project: libtracer
```

### The splitter

```{doxygenenum} tr::net::can::can_frame_mode_t
:project: libtracer
```

```{doxygenfunction} tr::net::can::can_frame_count
:project: libtracer
```

```{doxygenfunction} tr::net::can::can_frame_at
:project: libtracer
```

```{doxygenfunction} tr::net::can::can_max_data
:project: libtracer
```

```{doxygenfunction} tr::net::can::can_fd_dlc_round_up
:project: libtracer
```

```{doxygenvariable} tr::net::can::kCanClassicMaxData
:project: libtracer
```

```{doxygenvariable} tr::net::can::kCanFdMaxData
:project: libtracer
```

### Reassembly

```{doxygenclass} tr::net::can_reassembly_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::reassembly_key_t
:project: libtracer
:members:
```

### The bus binding

```{doxygenstruct} tr::net::can_frame_data_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::can_link_t
:project: libtracer
:members:
```

```{doxygenfunction} tr::net::can_max_len
:project: libtracer
```

```{doxygenfunction} tr::net::can_rx_admissible
:project: libtracer
```

```{doxygenfunction} tr::net::can_tx_admissible
:project: libtracer
```

```{doxygenclass} tr::net::socketcan_link_t
:project: libtracer
:members:
```

```{doxygenstruct} tr::net::transport_can_config_t
:project: libtracer
:members:
```

The two sentinels its liveness fields default to. They are published because the struct's own
member docs `@ref` them, and an `@ref` to a symbol no page publishes is a dead link the docs
gate rejects — the same rule that forbids `@ref`-ing a private.

```{doxygenvariable} tr::net::kCanDefaultPeerTtl
:project: libtracer
```

```{doxygenvariable} tr::net::kCanRxTtlFromPeerTtl
:project: libtracer
```

```{doxygenvariable} tr::net::kCanMaxGroupSlices
:project: libtracer
```

The first slot the endpoint allocator may hand out, published under the same rule: it is
the value `alloc_base` wraps back to, so `dropped_stale_binding()`'s doc `@ref`s it when it
explains how the receiver observes a lap.

```{doxygenvariable} tr::net::kCanFirstDataEndpoint
:project: libtracer
```

```{doxygenclass} tr::net::can_transport_t
:project: libtracer
:members:
```

```{doxygenclass} tr::net::can_tx_pool_t
:project: libtracer
:members:
```

See: [reference §CAN transport](../reference/14-can-transport.md) (the narrative),
[transport](transport.md) (the seam `transport_can` implements),
[views](views.md) (the subview machinery the splitter uses),
[fwd-router](fwd-router.md).
