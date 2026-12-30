# At the socket: gather, more-follows, wakes and reads

## In one paragraph

At the socket the costs are syscalls, TCP segments and task wakes, and four techniques merge
them. Every link hands a frame to the socket as one gather list, so a header and its payload
pieces leave in one `writev` or `sendmsg` with no flattening copy. Every TCP and WebSocket socket
has Nagle's algorithm off, so a frame leaves the moment it is written; a producer that knows
more frames follow can hold each write with `tr::net::more_follows_t`, and on Linux the burst
then leaves in full segments. On the receiving side the lwIP adapter wakes its task once per
burst, not once per event, and a stream server reads each session at most twice per pass, so one
busy peer cannot hold the driver. None of them reads a clock or keeps a library buffer.

## The picture

```{mermaid}
:caption: "Three frames written back to back over TCP on Linux, without and with the hint."
sequenceDiagram
    accTitle: A burst of three frames with and without more_follows_t on Linux
    accDescr: Without the hint, each of three writes leaves as its own TCP segment because Nagle's algorithm is off. With the hint alive on the first two writes, they are written with MSG_MORE and held in the kernel's send queue; the third write, made with no hint, sends all three frames in one full segment.
    participant P as producer thread
    participant K as Linux socket
    participant W as wire
    Note over P,W: no hint
    P->>K: write frame 1
    K->>W: segment
    P->>K: write frame 2
    K->>W: segment
    P->>K: write frame 3
    K->>W: segment
    Note over P,W: more_follows_t on frames 1 and 2
    P->>K: write frame 1, MSG_MORE
    P->>K: write frame 2, MSG_MORE
    P->>K: write frame 3, no hint
    K->>W: one segment: frames 1 to 3
```

## When you need it

The gather list, the doorbell and the read pass act on their own. The hint is yours: use it when
one thread writes several frames back to back to the same TCP or WebSocket peers, such as a
batch of updates or a sweep of many vertices, and the peer or the network pays per segment.
Skip it for a lone frame, for UDP, and on lwIP, where it changes nothing about timing.

## How it works

### `more_follows_t`, per platform

| | Linux | lwIP (ESP-IDF v6.0) |
| --- | --- | --- |
| A hinted write | held in the kernel's send queue (`MSG_MORE`) | leaves at once, measured on an ESP32-C6: under `TCP_NODELAY`, `tcp_output` runs after every write |
| The burst's unhinted last write | sends everything held | sends as usual |
| Segments merge | yes, into full segments | only while a segment waits to be sent: the peer's window, or a refused transmit |
| A burst whose last write never reaches a socket | held until the next write, an ACK of data in flight, or the kernel's probe timer at the retransmission timeout, at least 200 ms | nothing is held |
| PSH bit | set on the unhinted write | clear on every write of more than one piece, hinted or not, so on every WebSocket data frame (header, then payload); a one-piece write carries PSH unless it is hinted |

| | |
| --- | --- |
| API | `tr::net::more_follows_t more(bool more = true);`, a scope guard; scopes nest and each restores what it found |
| Default | no guard: every write leaves at once |
| Covers | every stream write the thread makes while the guard lives, including the library's own replies and control-lane frames on that thread |
| Not read by | the UDP link and the HTTP responder |
| Trades away | on Linux, up to 200 ms on any socket whose last write was hinted |

Write the last frame of a burst with no guard alive, to every subscriber the burst reached,
and keep the guard's scope to the burst's own writes. The
[transport module page](../../modules/transport.md#the-egress) carries the full API text.

### Gather, wake and read

| Technique | Merges | Selected by | Default |
| --- | --- | --- | --- |
| Scatter-gather send | a frame's framing, head spans and payload pieces into one `writev` or `sendmsg` | `transport_t::send` takes a gather list; it is the one required send | always |
| One doorbell per burst | an inbound burst's events into one wake of the driving task | the lwIP wait adapter; its table is sized by `CONFIG_LWIP_MAX_SOCKETS`, 4 B and 1 bit per socket | always on lwIP; epoll and the polled loop need no doorbell |
| Bounded read pass | reads of one session per pass | `slot_server_t::kReadsPerPass`, compile-time | 2, each only while the session's egress is idle |

```{mermaid}
:caption: "Legend: green = vertex, grey dashed = not the library. The receiving side of a burst."
flowchart LR
    accTitle: One wake per burst and a bounded read pass on the receiving node
    accDescr: lwIP callbacks for a burst of inbound events set pending bits; only the first rings the doorbell, waking the driving task once. The task runs a pass that reads each ready session at most twice, and only while that session's egress is idle; frames land in the receiving vertex.
    E["lwIP callbacks: a burst of events"]:::notlib -->|"first event rings the doorbell"| T["driving task: one wake"]
    T -->|"at most 2 reads per session, egress idle"| R("receiving vertex"):::vertex
    T -.->|"egress busy: pause reads"| E
```

One read completes at most three WebSocket frames or two TCP records, so a stalled session's
own replies always fit its control lane ([In the egress](egress.md)). The read pass replaced an
older drain of many frames per wake, whose ESP-IDF link and setting are deleted.

## Cost

### Wire bytes

None of these changes a frame's bytes. The hint changes how frames share segments:

| Frame | Segments per frame, no hint | With `more_follows_t` | Nagle on, for reference |
| ---: | ---: | ---: | ---: |
| 64 B | 0.87 | 0.006 | 0.027 |
| 1 KiB | 0.52 | 0.034 | 0.041 |
| 4 KiB | not measured | not measured | not measured |
| 16 KiB | not measured | not measured | not measured |

Measured once, on Linux loopback, a blast to one WebSocket subscriber, for #3225 (coalesce
back-to-back frames), and recorded in its changelog fragment; no bench row holds it, and a
`perf-local` blast row would. At 4 KiB and above a frame fills several segments by itself, so the
hint saves at most a tail segment per frame (estimate). On the ESP32-C6, a burst of 8 frames
arrived as 2 to 8 segments in one capture taken on the receiving host. #3339 (state what lwIP does
with PSH, merged) attributes that to the receiving host's GRO merging segments that carry no PSH,
which a capture with GRO and LRO off has still to confirm.

### Allocations

None. The hint is a thread-local flag; held bytes sit in the socket's own send queue. The gather
list lives on the caller's stack. The doorbell is a binary semaphore on the driving task's stack.

### Latency

4 syscalls per relayed frame for the WebSocket and TCP relays at 64 B, 1 KiB, 4 KiB and 16 KiB
(ledger `syscalls`, rows `ws-relay-srv` and `tcp-relay-srv`), and 0 idle wakeups per second
(ledger `idle_wakeups`). A held Linux burst whose last write is missing arrives after the probe
timer: about 207 ms for a lone held write on loopback. The doorbell's saving, one wake per burst
where there was one control-socket round trip per frame per peer, is not benched (estimate); a
wake-count row on the C6 would measure it.

### Flash and RAM per target

| Target | RAM | Flash |
| --- | --- | --- |
| NARROW | none for the hint, the gather list or the read pass | not isolated: inside each link's size-gate row |
| MID | the lwIP adapter's table, 4 B and 1 bit per socket of `CONFIG_LWIP_MAX_SOCKETS` | as NARROW |
| WIDE | none | as NARROW |

## What the library does not do

- It keeps no send buffer and runs no flush timer: held bytes are the kernel's.
- It does not batch UDP receives: `recvmmsg` is noted as a later option, with no issue.
- It does not set PSH itself on lwIP; doing so would need a contiguous copy of a gathered write.

## Pitfalls

- **Symptom:** the last frames of a burst arrive about 200 ms late on Linux. **Cause:** the burst
  ended with a hinted write, or its last write missed some sockets the burst wrote. **Fix:**
  write the last frame with no guard alive, to every subscriber the burst reached.
- **Symptom:** replies are delayed during a burst. **Cause:** a guard scope wider than the burst
  also held the replies its thread sent. **Fix:** scope the guard to the burst's own writes.

## Where the rules live

**Normative source:** [v1 §1](../../spec/v1.md#1-scope) leaves the transport below the TLV to
its binding, so none of this is normative; the frames are [v1 §3](../../spec/v1.md#3-wire-format).

**Exercised by:** `ws_more_follows_test`, `lwip_socket_write_test`, `wait_lwip_doorbell_test`,
`wait_module_test`, `ws_reply_backpressure_test`, `tcp_reply_backpressure_test`.

Next concept: [Across a hop](hops.md). Go deeper:
[reference 22 §3.4](../../reference/22-backpressure-and-sizing.md#34-mixed-control--stream-on-one-link),
then the [transport module's egress](../../modules/transport.md#the-egress), then
[v1 §1](../../spec/v1.md#1-scope).
