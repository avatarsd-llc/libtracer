# ESP-IDF integration

Packages the libtracer C++ reference core as an [ESP-IDF](https://docs.espressif.com/projects/esp-idf/) component, so an ESP-IDF project can depend on libtracer through the component manager.

## Supported ESP-IDF versions

**ESP-IDF 5.5.5 or later in 5.5, and 6.0.3 or later from 6.0** (`idf_component.yml`). Earlier versions are not supported: 5.3.x, 5.4.x, 5.5.0–5.5.4 and 6.0.0–6.0.2. `httpd_ws_link.cpp` repeats the range as a compile-time check, for a build that compiles it without the component manager. With `CONFIG_LIBTRACER_WS_SERVER=y` the build also requires `CONFIG_HTTPD_QUEUE_WORK_BLOCKING=n`, the default.

## Use

### As a local component (vendored)

The component is the `libtracer/` subfolder (its folder basename is the ESP-IDF component name, so dependents `REQUIRES libtracer`). Point `EXTRA_COMPONENT_DIRS` straight at it, or symlink/copy it under your project's `components/`:

```cmake
# top-level CMakeLists.txt
set(EXTRA_COMPONENT_DIRS "path/to/libtracer/integrations/esp-idf/libtracer")
```

The component's `CMakeLists.txt` references the core sources in `../../../core/`, so it must sit inside a checkout of the libtracer repo (it is the in-tree component, used in place, not a flattened copy). The bundled [`examples/`](examples/) wire it exactly this way.

### Via the component manager (planned)

Once published to the [ESP Component Registry](https://components.espressif.com/), add to `idf_component.yml`:

```yaml
dependencies:
  avatarsd-llc/libtracer: "^0.3.0"
```

## What the component packages

**The full node** ([#183](https://github.com/avatarsd-llc/libtracer/issues/183)) — everything a device shaped like the originating production firmware (an ESP32-C6 smart-agriculture node) needs to run libtracer as its MAIN transport:

| Layer | Sources | Notes |
| --- | --- | --- |
| L2/L3 wire codec | `frame`, `tlv_arena` | arena decode (ADR-0041) included |
| L0/L1 substrate | `mem_heap`, `mem_pool`, `rope` | `pool_t` = the bounded MCU backend |
| L4 graph runtime | `path`, `graph` | read / write / await, `:children[]`, `:subscribers[]` |
| net plane | `op_resolve`, `fwd_router`, `transport_vertex`, `loopback` | explicit-source-routed FWD (ADR-0040); `child_registry` is header-only |
| socket transports | `transport_udp`, `transport_tcp` | lwIP BSD sockets on chips, glibc on the `linux` target |
| WebSocket | **`httpd_ws_link.cpp`**, **`esp_ws_client_link.cpp`** (this component) on chips; `transport_ws` on `linux` | ESP-IDF WebSocket is IDF-native and never POSIX — see below |
| CAN transport | `transport_can` + **`twai_link.cpp`** (this component) | framing/advertise/reassembly are portable & host-tested; the TWAI link is the on-chip `can_link_t` |

**Platform TU selection is a build-system concern** (the no-feature-macro ruling — no `#ifdef`s in shared sources): chip targets compile `socketcan_link_stub.cpp` (SocketCAN is Linux-only) plus `twai_link.cpp`; the `linux` host target compiles the real `socketcan_link.cpp` and no TWAI. The WebSocket plane follows the same rule (next section).

### The WebSocket plane: IDF-native on chips, portable on `linux`

**ESP-IDF WebSocket never uses core's POSIX transport** ([#947](https://github.com/avatarsd-llc/libtracer/issues/947) ruling). The IDF-native links do make single-buffer lwIP socket calls on the socket ESP-IDF owns: socket options, and since [#2787](https://github.com/avatarsd-llc/libtracer/issues/2787) the client's frame write, one `send()` with `MSG_DONTWAIT` (as the httpd link's already was). Core's `ws_server_transport_t` / `ws_client_transport_t` are the **host** implementation, and a chip build does not compile them at all — not as a footprint preference but as a correctness one. Their scatter-gather egress (`posix_endpoint_t::write_all_iov`) asks `sendmsg` for `MSG_NOSIGNAL`; lwIP *defines* that flag but `lwip_sendmsg` rejects any flag outside `MSG_DONTWAIT|MSG_MORE` with `EOPNOTSUPP`, which `write_all_iov` reads as peer-gone. On silicon the portable server therefore accepts connections, completes the RFC 6455 handshake, answers PINGs — and silently discards **every** data frame ([#948](https://github.com/avatarsd-llc/libtracer/issues/948)).

So on a chip target the plane is:

| Role | Type | Backed by | Gated on |
| --- | --- | --- | --- |
| serve | `tr::net::httpd_ws_link_t` | `esp_http_server` (stand up its own, or adopt the running SPA server) | `CONFIG_LIBTRACER_WS_SERVER` (selects `CONFIG_LIBTRACER_BUS_LINKS` and `CONFIG_HTTPD_WS_SUPPORT`) |
| dial | `tr::net::esp_ws_client_link_t` | `tcp_transport`, framed by core's `ws_framing_t` | `CONFIG_LIBTRACER_TRANSPORT_WS` |

Neither is a factory entry: the application constructs the link and hands it in with `transport_vertex_t::provide_link`. Consequently a chip build registers **no** `ws` kind in the built-in catalog, and a creator-endpoint SPEC carrying `kind=ws` with no staged link answers `SCHEMA_NOT_FOUND`. The `linux` target keeps the portable pair — it has glibc's `sendmsg` and no `esp_http_server`.

For the dial link the recipe has one more step ([#1102](https://github.com/avatarsd-llc/libtracer/issues/1102), ADR-0081): construct `esp_ws_client_link_t`, `provide_link`, then issue the creating write to the module's `conn` endpoint. The link holds its first dial until `start_receiving()` — which the creating write calls once the receiver sink is installed — so a peer's push-on-connect cannot arrive before a sink exists and be dropped silently ([#2249](https://github.com/avatarsd-llc/libtracer/issues/2249) made this the only mode). A link that is never armed **never dials**, and since [#1606](https://github.com/avatarsd-llc/libtracer/issues/1606) it has no recv thread either: `start_receiving()` spawns it. Since [#2484](https://github.com/avatarsd-llc/libtracer/issues/2484) the link reads raw bytes from `tcp_transport` and frames them with core's WebSocket rules, the ones core's own links and `httpd_ws_link_t` use: it holds no read buffer (`rx_bytes` is a receive cap, and a frame or fragmented message over it closes the connection, counted on `drop_stats().malformed_rx`), each inbound frame is received into a block of its exact length and each send draws its own frame. So a link that is dialling an unreachable peer holds its dial slot, its object and its recv thread, plus a transport only while a dial is in flight.

`tools/check_esp_ws_plane.py` is the gate: zero `ws_server_transport_t` / `ws_client_transport_t` symbols in the linked chip ELF (`nm`), the portable TUs uncompiled, and both native links still built.

### lwIP portability audit (what the socket transports use)

The transports compile against lwIP's BSD-socket layer **unmodified — no shim was needed**: `sendmsg`/`iovec` gather writes (the rope-to-wire path), `getsockname`, `poll` (the wait module's poll adapter, woken by a loopback datagram socket, so `LWIP_NETIF_LOOPBACK` must stay on; #2147), `TCP_NODELAY`, `inet_pton`. The one MCU-relevant behavior fix landed in core (macro-free): `udp_transport_t` sizes its RX segments to one byte past `min(max_frame, backend->max_segment_size())`, with `max_frame` one MTU (1,472 B) when unset, so a `pool_t` with MTU-sized slots receives datagrams instead of dropping them, and the receiving thread no longer carries a 64 KiB scratch frame on its (small) stack.

**One audited item was wrong, and is now known-wrong:** this list used to claim `MSG_NOSIGNAL` was fine because lwIP defines it and has no SIGPIPE. It defines it and then *refuses* it — `lwip_sendmsg` returns `EOPNOTSUPP` for it. `lwip_send` ignores unknown flags, so single-buffer writes are unaffected and only the **gather** path breaks. That is what removed WebSocket from this list; `transport_tcp` still rides the same `write_all_iov` and remains on ESP-IDF pending a separate ruling ([#948](https://github.com/avatarsd-llc/libtracer/issues/948)).

### Why the WebSocket server link copies each payload into lwIP

Line references below are to ESP-IDF v6.0.3, the release line the `esp-idf` workflow's on-chip builds use (`espressif/idf:release-v6.0`), paths relative to the ESP-IDF root.

**Where the copy is.** A retained push on `httpd_ws_link_t` is written from the block the value was published in: the link gathers no payload, and `write_rest` hands the frame header, the staged bytes and the value's own links to `sendmsg` as separate iovec parts, one write for up to `kWriteParts` parts (`integrations/esp-idf/libtracer/httpd_ws_link.cpp:httpd_ws_link_t::write_rest`, which calls `send_gathered`, whose `::sendmsg` is the write). On the httpd task the staged frames are flushed in place; from another task one flush is posted (`httpd_ws_link_t::ring_doorbell`). Either way each destination session gets its own write on the socket `esp_http_server` owns, and lwIP's BSD socket layer copies the bytes into that connection's send buffer. The cost is therefore one copy per destination session, bounded per connection by `TCP_SND_BUF` (`components/lwip/port/include/lwipopts.h:627`, from `CONFIG_LWIP_TCP_SND_BUF_DEFAULT`, default 5760 at `components/lwip/Kconfig:671-673`).

**Why the socket layer copies.**

- `lwip_send` and `lwip_sendmsg` build their write flags with `NETCONN_COPY` unconditionally (`components/lwip/lwip/src/api/sockets.c:1453` and `:1496`).
- They accept no zero-copy flag: `lwip_sendmsg` rejects any flag outside `MSG_DONTWAIT | MSG_MORE` with `EOPNOTSUPP` (`sockets.c:1487`), and `lwip_send` only reads `MSG_MORE` and `MSG_DONTWAIT` (`sockets.c:1453-1455`).
- ESP-IDF's lwIP port sets `LWIP_NETIF_TX_SINGLE_PBUF` to 1 (`components/lwip/port/include/lwipopts.h:765`), and with it `tcp_write` adds `TCP_WRITE_FLAG_COPY` to whatever flags it is given (`components/lwip/lwip/src/core/tcp_out.c:425-428`).
- lwIP's TCP write call, `tcp_write`, takes a data pointer and a length (`tcp_out.c:392-393`); the netconn layer calls it with the flags it was handed (`components/lwip/lwip/src/api/api_msg.c:1795`).

**What the copy gives.** The bytes a peer has not acknowledged live in that peer's own connection, which is the receiver-pays rule of [ADR-0087](../../docs/adr/0087-the-peer-path-is-one-frame-ingress-one-shared-egress-frame-one-wait-module-per-node.md). A by-reference send would keep the published block referenced until the peer acknowledges the bytes.

**The decision for this link.** `httpd_ws_link_t` uses only public socket calls on the socket `esp_http_server` owns. It does not depend on a modified lwIP or on lwIP's internal headers, and it offers no build option that does.

**Where a by-reference send belongs.** On the own-server link of ADR-0087 section 4, which owns its connections, as a compile-time policy that is off by default. A size threshold selects the frames sent by reference. A per-session bound limits the bytes a session keeps referenced. A build-time check confirms that the lwIP configuration in use sends without copying.

**A configuration knob that exists now.** `CONFIG_LWIP_TCP_OVERSIZE` is a choice of three options (`components/lwip/Kconfig:789-809`), which the port maps to `TCP_OVERSIZE`, the most bytes `tcp_write` may allocate ahead of time (`components/lwip/port/include/lwipopts.h:636-650`):

| Option | `TCP_OVERSIZE` |
| --- | --- |
| `CONFIG_LWIP_TCP_OVERSIZE_MSS` (the default) | `TCP_MSS` |
| `CONFIG_LWIP_TCP_OVERSIZE_QUARTER_MSS` | `TCP_MSS/4` |
| `CONFIG_LWIP_TCP_OVERSIZE_DISABLE` | `0` |

A smaller setting is the application's knob for small frames: its Kconfig help says 25% MSS may save some RAM when only small amounts of data are transmitted, and that the setting makes no difference to sockets with Nagle's algorithm disabled (`components/lwip/Kconfig:795-802`). This page gives no recommendation between the three options.

### TWAI `can_link_t` (`include/libtracer_esp/twai_link.hpp`)

`tr::net::twai_link_t` implements the same seam `socketcan_link_t` implements, over the `esp_driver_twai` node API: **classic CAN 2.0 only** (TWAI has no FD — configure `transport_can` as `CLASSIC`), 29-bit extended IDs (the CAN-ID *is* the path, ADR-0022). The driver's RX-done callback runs in ISR context and only copies the frame into a FreeRTOS queue; a dispatch thread pops and feeds `transport_can` — user code never runs in the ISR. That dispatch thread is spawned by `start()`, the seam's second phase ([#1186](https://github.com/avatarsd-llc/libtracer/issues/1186)), not by the constructor: the controller comes up at construction and the ISR fills the queue, but nothing is delivered until the owner has registered its sink and started the link (`transport_can` does both for a link handed to it). The framing/advertise/reassembly layers above the seam are covered by the host test suite (`core/tests/transport_can_test.cpp` over a fake link); **bus-level validation on a real transceiver is an on-silicon checklist item on #183**, not a CI gate.

## Examples

| Example | Target(s) | What it proves |
| --- | --- | --- |
| [`examples/inprocess_mirror/`](examples/inprocess_mirror/) | chips | P0 in-process profile: register / write / read / await on FreeRTOS |
| [`examples/host_smoke/`](examples/host_smoke/) | `linux` | the component as a host_test dependency (no FreeRTOS tasks, no esp_log) |
| [`examples/full_node/`](examples/full_node/) | chips + `linux` | **the origin-firmware shape**: one-slab recipe, sensor vertex, config-created UDP listener via the `/net/udp-server/conn` creator endpoint, remote subscriber fan-out |
| [`examples/transport_footprint/`](examples/transport_footprint/) | esp32c6 (CI only) | footprint-only: links the CAN (TWAI) and WebSocket (httpd server + client) links that full_node drops, so `tools/esp_size_gate.py --image transport_footprint` can pin their flash rows (#2678); never flashed |
| [`examples/concepts/`](examples/concepts/) | chips + `linux` | six one-concept apps on the static-arena default: minimal setup, arena sizing, a `tr::no_guard_t` root, one link, the `:stats.mem.*` sub-pools, a request and its reply over two Noise links; each has a page under `docs/examples/esp-idf-*.md` |

### full_node (the #183 readiness example)

The device node wires the **one-slab recipe (ADR-0039/0042) concretely**: one static slab in TWO regions — front → `pool_t` (RX datagram segments; exhaustion = backpressure, never OOM), back → a `tr::mem::pool_source_t` (the router's **long-lived link state**). No `std::pmr` arena: nothing in the example or the component draws from one, and no core seam takes a `memory_resource` any more. The link region holds that link state (receive contexts, a bus mount's token cache, interned link kinds, the NAME→link demux chunks). It came off the pmr resource with #603 defect 1, when it also held the per-link label tables a peer's `ADVERTISE` grew on a receive thread, pre-ACL: pmr cannot report exhaustion by value, so on `-fno-exceptions` that was a peer-triggerable reboot. Those tables were retired with `COMPACT` (#1951), and no peer frame binds router state any more. It is a **recycling** `pool_source_t` and not a `bump_source_t` because link state is long-lived and churns as links come and go, and both of its bounds — the slab span and the `size_class_t` span — are injected and **reported at bring-up**, so the sizing is a measurement to check rather than a constant to trust (the self-proof prints bytes used, size classes used and blocks overflowed). Since #588 the terminus **arena** is still not slab-bound — it draws from the router's nothrow `rx` block source, which this example leaves at its default (the net sub-pool, the static arena on this target), as are the graph's own three seams (the example default-constructs the graph). So the slab bounds the RX segments and the router's link state, not yet the whole steady state; bounding the arena is a separate follow-on because ADR-0067 §3 wants a **per-child** source there rather than one shared across receive threads, which is a different topology from the single shared source the link-state plane wants. See `docs/reference/09-memory-substrate.md`. Connections are **config-created**: the application declares a module with `register_module`, and `write /net/<module>/conn <- SPEC{name, config{kind=udp, port}}` constructs and owns the real socket (ADR-0027, RFC-0014 §2) — same for the `tcp` kind via the built-in catalog. The superseded `/net:children[]` creation spelling was retired at RFC-0014 S7; `:children[]` here is a read-only enumeration. `ws` is not in that catalog on a chip target (see [the WebSocket plane](#the-websocket-plane-idf-native-on-chips-portable-on-linux)); it is staged with `provide_link`.

On the `linux` target CI also **runs** it: an in-process host-peer node dials the device node over **real loopback datagrams** and drives `FWD{READ}` → reply, `:subscribers[]` subscribe carrying a `durability_request` → latch (RFC-0022 §3.A), and device write → remote fan-out observed via `graph.await`. On a chip it parks in the publish loop; set Wi-Fi credentials via `idf.py menuconfig` (*full_node example*) to make the same listener reachable from a LAN host (the on-silicon e2e).

```bash
cd integrations/esp-idf/examples/full_node
idf.py set-target esp32c6
idf.py build      # produces build/full_node.{elf,bin}
```

Or in the official Docker image, no local toolchain needed:

```bash
docker run --rm -v "$PWD:/p" -w /p/integrations/esp-idf/examples/full_node \
  espressif/idf:release-v6.0 bash -c "idf.py set-target esp32c6 build"
```

## Memory budget (measured per CI run)

Footprint numbers are **measured and published on every run of the `full-node` CI job** — this README deliberately carries no copied-in numbers (they would go stale the next time a source file changes). To read the current numbers:

1. Open the latest [`esp-idf` workflow run](https://github.com/avatarsd-llc/libtracer/actions/workflows/esp-idf.yml) → the **`full-node (esp32c6)`** (or `esp32c3`) job.
2. The **job step summary** carries a markdown table with the **libtracer component's own contribution** (flash = text+rodata, static RAM = data+bss+iram, from `esp-idf-size --archives` on `libtracer.a`) next to the whole-image totals, plus a per-memory-type breakdown.
3. The same numbers are attached as a machine-readable **`footprint-<target>` JSON artifact**, and the raw `idf.py size` / `idf.py size-components` tables are in the `Report footprint` step log.

What is measured: the `full_node` build (`espressif/idf:release-v6.0`, built `-Os` — the example sets `CONFIG_COMPILER_OPTIMIZATION_SIZE`, overriding IDF's default `-Og`, so the footprint reflects a size-optimized deployment) — graph + fwd_router + transport_vertex + udp/tcp/ws/can transports + TWAI link, plus the example app and IDF's Wi-Fi/lwIP stack.

The footprint is **tracked, never gated**: [`tools/esp_size_gate.py`](../../tools/esp_size_gate.py) reports the libtracer component's flash and static-RAM contribution and sets no ceiling on either (it fails the job only if it cannot parse the size output). That is deliberate — a ceiling in this repo would police a number nobody deploys, and the library must stay free to serve the thinnest possible client; what has to fit is *your* image on *your* target, so arm a ceiling in your own build if you have one (pass `--max-flash-bytes` / `--max-static-ram-bytes`). Regressions are caught by reading the published numbers run to run — the current figures live in the `footprint-<target>` CI artifact and the job's step summary, and are not copied here (they would go stale). The library holds no internal buffers: its static RAM is a few hundred bytes of function-local bookkeeping, a property tracked and reviewed rather than enforced by a ceiling.

Steady-state heap is what you configure: the full_node example runs its RX segments and router tables out of a **14 KiB static slab** (12 KiB pool → 7 × 1536 B datagram slots + 2 KiB link-state source); each live socket transport additionally owns one recv thread (stack below).

## Recommended sdkconfig

These lines are the component's recommended IDF configuration for any node that moves libtracer traffic over lwIP. They set options of other IDF components, so the libtracer component cannot set them itself: copy them into your project's `sdkconfig.defaults`. The networked examples (`full_node`, `concepts/one_link`) carry them.

```ini
# lwIP core locking (#2131): a socket call takes the lwIP core mutex in the calling task
# instead of a message round trip to the tcpip task.
CONFIG_LWIP_TCPIP_CORE_LOCKING=y
CONFIG_LWIP_TCPIP_CORE_LOCKING_INPUT=y
# Required, not just recommended (#2147): the wait module's poll adapter wakes through a
# loopback datagram socket. IDF's default is y; the component refuses to configure without it.
CONFIG_LWIP_NETIF_LOOPBACK=y
```

**What the wait module needs (#2147).** On a chip the wait module's poll adapter needs `CONFIG_LWIP_NETIF_LOOPBACK=y`, and the component's CMake stops with an error when it is off. Each module also holds one doorbell socket, so the full node uses 4 of lwIP's default 10 sockets (`CONFIG_LWIP_MAX_SOCKETS`), up from 2; raise that limit if your node opens more links. The C6 cost is measured in a later hardware batch.

**Why core locking.** IDF ships `CONFIG_LWIP_TCPIP_CORE_LOCKING=n`. With it off, every lwIP socket call from a task (`recv`, `send`, `sendto`) posts a message to `tcpip_thread` and blocks on a semaphore until that task has run it: 2 task switches, 1 mailbox post and 1 semaphore pair per call. With it on, the call takes the core mutex and runs in the calling task. `_INPUT` makes the netif input path (the Wi-Fi or Ethernet driver task) take the same mutex instead of posting each received packet to `tcpip_thread`. The counts below are estimates from reading the code paths, not silicon measurements:

| path, per frame | switches, locking off | switches, locking on |
| --- | --- | --- |
| `httpd_ws_link_t` inbound frame (4 `lwip_recv`: 3 for the header and mask, 1 for the payload, plus the `select` wake) | about 9 | about 1 (the `select` wake) |
| `httpd_ws_link_t` frame queued from another task, per peer (`httpd_queue_work` control `sendto`, then 2 `lwip_send`) | 7 to 8 | about 1 to 2 |
| `httpd_ws_link_t` push on the httpd task, per peer (no control message, one gathered `lwip_sendmsg`) | about 2 | about 0 to 1 |
| `esp_ws_client_link_t` (dialer), each way (2 transport reads or writes) | 4 | about 2 |

The number of socket calls does not change; each one becomes an uncontended mutex pair in place of a cross-task round trip. The cost is that the core mutex is now shared by the httpd task, the driver input path and the application's socket tasks. FreeRTOS mutexes have priority inheritance, so a low-priority task holding it is boosted rather than starving the input path. The latency at 64 B, 1 KiB and 4 KiB and the switch count per frame on silicon have not been measured yet: that run is part of the next hardware bench batch.

### A trimmed mbedTLS for a Noise link

`CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` uses five PSA mechanisms: X25519, ChaCha20-Poly1305, SHA-256, HKDF over HMAC-SHA-256, and PSA's random source. It never stores a key persistently. At ESP-IDF's defaults, mbedTLS's PSA core still links every other algorithm it dispatches to. An image that uses PSA only for the Noise link can turn those off. ESP-IDF 6.0 has no option for most of them, so the trim has three parts.

In the project's `CMakeLists.txt`, after `include(.../project.cmake)`, build only the components the app requires. Without this, `wpa_supplicant` is built and needs ECDSA and the PK writers:

```cmake
idf_build_set_property(MINIMAL_BUILD ON)
```

In `sdkconfig.defaults`, drop the TLS key exchanges and X.509 features that need RSA or ECDSA. The component's WebSocket plane requires `esp-tls`, which selects TLS, so TLS itself stays on with a PSK key exchange. It stays only so the image links: the header below turns off the TLS 1.2 key derivations (`PSA_WANT_ALG_TLS12_PRF` and `PSA_WANT_ALG_TLS12_PSK_TO_MS`), so TLS does not work at run time in the trimmed image. Use it only for an image that opens no TLS connection:

```ini
CONFIG_MBEDTLS_X509_CRL_PARSE_C=n
CONFIG_MBEDTLS_X509_CSR_PARSE_C=n
CONFIG_MBEDTLS_X509_RSASSA_PSS_SUPPORT=n
CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=n
CONFIG_MBEDTLS_PSK_MODES=y
CONFIG_MBEDTLS_KEY_EXCHANGE_PSK=y
CONFIG_MBEDTLS_KEY_EXCHANGE_RSA=n
CONFIG_MBEDTLS_KEY_EXCHANGE_ECDHE_RSA=n
CONFIG_MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA=n
CONFIG_MBEDTLS_ERROR_STRINGS=n
```

In the header passed as `MBEDTLS_USER_CONFIG_FILE`, the one that sizes the key slots, turn off persistent keys and the PSA algorithms the link never asks for:

```c
#undef MBEDTLS_PSA_CRYPTO_STORAGE_C
#undef PSA_WANT_ALG_RSA_OAEP
#undef PSA_WANT_ALG_RSA_PSS
#undef PSA_WANT_ALG_RSA_PKCS1V15_CRYPT
#undef PSA_WANT_ALG_RSA_PKCS1V15_SIGN
#undef PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_BASIC
#undef PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_IMPORT
#undef PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_EXPORT
#undef PSA_WANT_KEY_TYPE_RSA_KEY_PAIR_GENERATE
#undef PSA_WANT_KEY_TYPE_RSA_PUBLIC_KEY
#undef PSA_WANT_ALG_ECDSA
#undef PSA_WANT_ALG_DETERMINISTIC_ECDSA
#undef PSA_WANT_ECC_SECP_R1_256
#undef PSA_WANT_ECC_SECP_R1_384
#undef PSA_WANT_ECC_SECP_R1_521
#undef PSA_WANT_ECC_SECP_K1_256
#undef PSA_WANT_ECC_BRAINPOOL_P_R1_256
#undef PSA_WANT_ECC_BRAINPOOL_P_R1_384
#undef PSA_WANT_ECC_BRAINPOOL_P_R1_512
#undef PSA_WANT_ALG_GCM
#undef PSA_WANT_ALG_CCM
#undef PSA_WANT_ALG_CCM_STAR_NO_TAG
#undef PSA_WANT_ALG_CMAC
#undef PSA_WANT_ALG_CBC_NO_PADDING
#undef PSA_WANT_ALG_CBC_PKCS7
#undef PSA_WANT_ALG_CFB
#undef PSA_WANT_ALG_OFB
#undef PSA_WANT_ALG_SHA_1
#undef PSA_WANT_ALG_SHA_224
#undef PSA_WANT_ALG_SHA_384
#undef PSA_WANT_ALG_SHA_512
#undef PSA_WANT_ALG_SHA3_224
#undef PSA_WANT_ALG_SHA3_256
#undef PSA_WANT_ALG_SHA3_384
#undef PSA_WANT_ALG_SHA3_512
#undef PSA_WANT_ALG_MD5
#undef PSA_WANT_ALG_RIPEMD160
#undef PSA_WANT_ALG_TLS12_PRF
#undef PSA_WANT_ALG_TLS12_PSK_TO_MS
#undef PSA_WANT_ALG_TLS12_ECJPAKE_TO_PMS
#undef PSA_WANT_ALG_PBKDF2_HMAC
#undef PSA_WANT_ALG_PBKDF2_AES_CMAC_PRF_128
#undef PSA_WANT_ALG_JPAKE
#undef PSA_WANT_ALG_FFDH
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_BASIC
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_IMPORT
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_EXPORT
#undef PSA_WANT_KEY_TYPE_DH_KEY_PAIR_GENERATE
#undef PSA_WANT_KEY_TYPE_DH_PUBLIC_KEY
#undef PSA_WANT_KEY_TYPE_CAMELLIA
#undef PSA_WANT_KEY_TYPE_ARIA
#undef PSA_WANT_KEY_TYPE_DES
```

Measured on `examples/concepts/noise_link` for an ESP32-C6 with ESP-IDF 6.0 (mbedTLS 4) at `-Os`:

| image | flash code (`.text` + `.rodata`) | IRAM `.text` | `.data` | `.bss` |
| --- | --- | --- | --- | --- |
| as shipped | 355,248 | 32,302 | 6,544 | 57,280 |
| `MINIMAL_BUILD` only | 335,502 | 29,148 | 5,968 | 57,248 |
| all three parts | 276,142 | 29,006 | 5,968 | 57,152 |

The crypto trim alone saves 59,360 B of flash. The trimmed image builds for the ESP32-C6. With the same `sdkconfig` lines and header, the example builds and passes (`RESULT ok`) on the `linux` target under ESP-IDF 5.5, without `MINIMAL_BUILD`, which that target does not link with. It has not been run on silicon. An image that also verifies certificates or uses TLS with certificates keeps the parts it needs: undefine only what nothing in the image uses.

## Configuration

The component exposes libtracer's build-time knobs through **Kconfig** (`idf.py menuconfig` → *libtracer*, or set them in `sdkconfig` / `sdkconfig.defaults` like any IDF option):

| Option | Type | Default | Effect |
| ------ | ---- | ------- | ------ |
| `CONFIG_LIBTRACER_WS_CLIENT_READ_TIMEOUT_MS` | int | 100 | `esp_ws_client_link_t`: how long the recv thread waits for bytes a positive poll already promised. Bounds a stall; paces nothing. |
| `CONFIG_LIBTRACER_WS_CLIENT_POLL_MS` | int | 200 | `esp_ws_client_link_t`: one recv-loop poll turn — the **teardown-latency** knob (a destructor cannot join the recv thread faster than one turn), traded against how often an idle link wakes the CPU. Since #1058 it genuinely *is* the dominant term: a teardown that lands mid-dial no longer waits the dial out (it condemns the dial and detaches the recv thread), so the worst case is this plus one write budget — a quarter of the task-watchdog period — rather than this plus half a watchdog period of dial on top. |
| `CONFIG_LIBTRACER_WS_CLIENT_RECONNECT_BACKOFF_MS` | int | 1500 | `esp_ws_client_link_t`: the wait before re-dialing a peer that is down, measured on the application's `now` passed to the link's `sweep` (milliseconds; #2337). Without `sweep`, the next send re-dials instead. A teardown never waits it out. Also what a refused admission costs before the next attempt. |
| `CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS` | bool | n | `esp_ws_client_link_t`: count failed dials (`stats_t::dial_attempts` / `dial_failures`) and log one WARN per failure, at most one a minute (#1606). Off, the link carries no dial counters, `stats_t` has no dial fields, and a failed dial logs nothing. Per image, not per link (#1662). |
| `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` | bool | n | Both WS links: keep the per-message traffic half of `link_counters_t` (`rx_frames`, `rx_bytes`, `tx_frames`, `tx_bytes`, `last_rx_us`). On, every delivered or written message takes a counter lock (the client's own mutex, the server's link-wide `peers_m_`) and a received one also reads the timer. Off, the fields are absent and the success path counts nothing; the drop counters, `tx_queue_peak` (#2464) and `connected_at_us` stay either way. Per image, not per link (#1663). |
| `CONFIG_LIBTRACER_BUS_LINKS` | bool | n | Binds `kBusLinks = true`: the ADR-0044 peer-named tier (#1670). Selected by `CONFIG_LIBTRACER_WS_SERVER`; CAN is only offered with it. Off, the image saves ~2 KB of rv32 flash. |
| `CONFIG_LIBTRACER_WS_SERVER` | bool | n | Compiles the WebSocket SERVER link `httpd_ws_link_t` (e.g. the SPA at `/tracer-ws`). It is a bus by construction, so it **selects** `CONFIG_LIBTRACER_BUS_LINKS` (and `CONFIG_HTTPD_WS_SUPPORT`); `httpd_ws_link.cpp` also `static_assert`s `kBusLinks`, so a bus-less WS server is a build error, never a runtime one. Needs `CONFIG_LIBTRACER_TRANSPORT_WS`. |
| `CONFIG_LIBTRACER_SELF_HEAL_LINKS` | bool | n | Compiles the RFC-0014 S5 liveness engine and binds `kSelfHealLinks = true`, so config-created udp/tcp/ws DIALs are minted `DORMANT` and self-heal (#1470, #1670). Off, they dial eagerly and the image saves ~4.3 KB of flash. |
| `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` | bool | n | Makes the Noise link (RFC-0033, `transport_noise.hpp`) usable over ESP-IDF's mbedTLS through PSA: the component defines `LIBTRACER_NOISE_CRYPTO_PSA` for every includer and requires mbedtls, and the option selects `CONFIG_MBEDTLS_CHACHA20_C`, `CONFIG_MBEDTLS_CHACHAPOLY_C` and, on ESP-IDF 5.5, `CONFIG_MBEDTLS_POLY1305_C` and `CONFIG_MBEDTLS_HKDF_C`. ESP-IDF's port already sets `MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS`, so a frame costs no allocation. The app sizes mbedTLS's static PSA key slots itself through `MBEDTLS_USER_CONFIG_FILE`: at least 6 per Noise link plus the image's other PSA users, each 32 B for Noise (the option's help has the header; `examples/concepts/noise_link` uses it). Header-only, so off compiles none of it. On an ESP32-C6 a link costs a 640 B object, its UDP carrier's 208 B included, and a session-state block from its `memory.state` sized by role: 352 B on DIAL, 296 B on LISTEN. Two links' 12 slots cost 820 B of `.bss` ([measured](../../docs/examples/esp-idf-noise-link.md)). [A trimmed mbedTLS](#a-trimmed-mbedtls-for-a-noise-link) saves about 59 KB of flash. A NARROW image that needs PSA for nothing else is better served by libsodium. |
| `CONFIG_LIBTRACER_CREATION_HOOKS` | bool | n | Binds `kCreationHooks = true`: a parent vertex can carry a creation hook (`graph_t::set_creation_hook`, RFC-0030 §7.2) that decides whether a data write to a missing child creates it (#2000). Off (the lean default, RFC-0030 §18 Q5), no vertex has a hook slot, `set_creation_hook` answers `SCHEMA_NOT_FOUND`, and such a write is refused with `not_found`. |
| `CONFIG_LIBTRACER_SESSION_ADMISSION` | bool | n | Binds `kSessionAdmission = true`: the graph carries `graph_hooks_t::session_admission`, a hook offered every remote subscription before its edge is added, keyed by the session it arrived on, which may refuse it with `BACKPRESSURE`, and told again when that session departs (#1841). Off (the lean default), the graph has no slot for it and the subscribe and departure paths pay nothing. |
| `CONFIG_LIBTRACER_READ_BUDGET` | int (0–254) | 0 | Binds `kReadBudget` (#2774): with a budget N, a READ this node terminates is answered `BACKPRESSURE` when it is beyond the session's N-th in the current run and at least two sessions have READ in that run; a session alone in a run, and every WRITE, subscribe, AWAIT, REPLY or forwarded frame, is never refused. The application closes a run with `fwd_router_t::close_read_run` on its own clock; the library reads none. 0 (the default) compiles the budget away: 0 bytes, no branch. |
| `CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES` | int (1–256) | 4 single-core, 16 otherwise | Process-wide vertex lock-stripe count — the **only** global mutable buffer libtracer links into a node. N stripes cost N × (92 B stripe + 16 B condvar) of `.bss` on esp32c6, reserved at link time; each stripe's FreeRTOS mutex is held inline (#2454), so none comes from the heap (independent of how many vertices you register). A vertex's stripe is chosen by hashing its pinned address, so lowering N only raises **control-plane** lock contention (ring trim, edge/ACL mutation, `await` wake) — the lock-free LKV read/write hot path is unaffected. On a single-core target (esp32c3/c6) the default 4 reclaims RAM at negligible cost; the multi-core default stays 16. |
| `CONFIG_LIBTRACER_PARK_STRIPES` | int (1–64) | 4 single-core, 8 otherwise | Mutex/condvar pairs in the park table `tr::park_wait` blocks on (contended egress writer roles, teardown drains): 100 B of `.bss` a stripe on esp32c6, no heap (#2454). A shared stripe costs a spurious wake, never a lost one. |

**Per-LINK sizing is NOT Kconfig, deliberately** (#1160). The numbers that are the WebSocket links' per-link RAM are **constructor arguments**, because a Kconfig value is per-image and two links in one image legitimately serve different peers: `httpd_ws_link_t(…, rx_scratch_bytes, tx_inline_bytes)` (0 = the published `kDefaultRxScratchBytes` / `kDefaultTxInlineBytes`: ~3.6 KiB per server link, plus a few words per admitted session for its TX slot, which references the shared frame instead of copying it, #2095) and `esp_ws_client_link_t(…, rx_bytes, tx_bytes, …)`. The effective values are readable at runtime — `rx_scratch_bytes()`, `tx_inline_bytes()`, `buffer_bytes()`, `peer_tx_bytes()` on the server; `rx_bytes()`, `tx_bytes()`, `timing()` on the client — so a node can report the ceiling that produced a drop instead of quoting a constant out of these sources.

The value is delivered as the ordinary constexpr `tr::graph::kVertexLockStripes` (ADR-0068). The component writes a generated `<libtracer/config_override.hpp>` — a fragment that inherits `tr::graph::default_config_t` and states only this knob and the other ESP-specific ones — into a directory listed before `core/include` in the component's public include dirs, where the checked-in `config.hpp` finds it with `__has_include`. One shared header per build, so the `inline constinit` stripe table's size can never diverge across TUs. (A bare `-D` no longer does anything; the Kconfig option is the knob.)

### The router's frame observer (application type, not Kconfig)

`config_t::frame_observer_t` (#2580) is a type the application writes, so Kconfig cannot carry it. Two CMake variables, set in the project's top-level `CMakeLists.txt` **before** `project()` (or passed as `idf.py -D…`), bind it (#2595):

| Variable | Value |
| --- | --- |
| `LIBTRACER_FRAME_OBSERVER_HEADER` | the header that defines the observer; a relative path is taken from the project directory |
| `LIBTRACER_FRAME_OBSERVER_TYPE` | the observer's fully qualified type name |

```cmake
set(LIBTRACER_FRAME_OBSERVER_HEADER "${CMAKE_CURRENT_LIST_DIR}/main/link_tally.hpp")
set(LIBTRACER_FRAME_OBSERVER_TYPE "::my_app::link_tally_t")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(my_app)
```

The generated `libtracer/config_override.hpp` then includes the header and binds `using frame_observer_t = <type>;` inside `esp_config_t`. Set both or neither; one alone is a configure error. Unset, the generated config is unchanged: no include, and the no-op `tr::net::no_frame_observer_t`.

**How the header reaches the router's compile.** The fragment includes the header by its absolute path, so no include directory is added for it: every TU that includes `config.hpp` (the component's own `fwd_router.cpp`, every other component TU, and your app's TUs) reaches the header through the fragment, and the header's own quoted includes resolve from its own directory. Two consequences follow. The header must include only the standard library and its own neighbours, never a libtracer header, because `config.hpp` is what includes it. And `on_frame` should be defined in the header (inline): the component's archive calls it, and a definition kept in the app's own component is a link dependency the component does not declare.

The type must be `static void on_frame(std::string_view) noexcept`; `fwd_router.hpp` checks it against the `tr::net::frame_observer` concept, so a wrong shape is a compile error. [`examples/full_node/`](examples/full_node/) binds a counting observer this way, `static_assert`s that `tr::graph::config_t::frame_observer_t` is that type, and its self-proof checks that the observer saw frames.

## FreeRTOS / threading notes

- **The transports spawn one recv thread each (a FreeRTOS task via `pthread_create`).** Every socket transport owns one recv thread; `transport_can`'s TWAI link owns one dispatch thread. **Right-size each one directly**: pass `recv_stack` (bytes) to the transport constructor, or set `twai_link_config_t::stack_size`, and it sizes just that thread — no need to inflate the **global** `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT`, which is paid by *every* pthread in the system (#486). A `0` (the default) keeps the global default. Size to the measured high-water mark (`uxTaskGetStackHighWaterMark`, surfaced in the `/system/tasks` census) plus margin — the ws/tcp serve loops carry ~4 KiB chunk buffers + TLV decode frames, so the ESP-IDF default 3 KiB is NOT enough for an un-sized global default (the example raises the global to **12 KiB** as the blunt fallback). Priorities follow `CONFIG_PTHREAD_TASK_PRIO_DEFAULT` (5) — below Wi-Fi/lwIP tasks, which is the right default: recv loops are throughput, not latency-critical ISR work.
- **`await` is a condvar wait** (`std::condition_variable` → pthread condvar): it blocks the calling task only, wakes on the producer's write, and honors the timeout via the FreeRTOS tick. Don't call it from timer-service or event-loop callbacks.
- **Single-core (esp32c3) sanity**: the refcount/`<atomic>` paths and the one-recv-thread-per-socket model have no core-affinity assumptions; the esp32c3 build is CI-gated. Runtime soak on c3 silicon is an on-silicon checklist item.
- **ISR discipline**: nothing in libtracer may be called from an ISR. The TWAI link is the pattern: ISR → FreeRTOS queue → dispatch thread → libtracer.

## Requirements

- **ESP-IDF v6.0** (tested in CI, GCC 15 toolchain) — libtracer's core is **C++23** (`std::expected`, `std::span`), which needs GCC 13+; CI pins `release-v6.0` for the chip targets and `release-v5.5` for the two `linux`-target jobs. The **component** requires ESP-IDF 5.5.5 or later in 5.5 and 6.0.3 or later from 6.0 (see *Supported ESP-IDF versions* above) — above both the C++23 compiler floor and the `esp_driver_twai` node API's IDF ≥ 5.5.
- `PRIV_REQUIRES pthread, lwip, esp_driver_twai` (chip targets) — all **private**: libtracer's public headers expose only libstdc++ headers, never `<pthread.h>` or lwIP/driver headers, so nothing propagates to dependents. On the `linux` target only pthread is required (sockets come from glibc).
- **Exceptions / RTTI** stay at the ESP-IDF default (**OFF**). Two of the three parts of that are true and one is not, and the distinction matters most on exactly this target:
  - **RTTI-free — true.** No `typeid`, no `dynamic_cast` anywhere in `core/include` or `core/src`.
  - **Links clean under `-fno-exceptions -fno-rtti` — true**, for the full-node profile including the examples; CI builds it for esp32c6, esp32c3 and `linux`.
  - **"Never throws" — FALSE.** The data path *reports* by value (`std::expected` / `status_t`) and draws peer-driven allocations from injected **nothrow** seams (ADR-0065), which is the shape worth relying on — but the tree is not throw-free, and under `-fno-exceptions` a throw is not an exception, it is `abort()` — a reboot. See the table below.

### The throwing site this component compiles in

It still reports exhaustion by throwing and is reachable by the local sender, so price it on a node that must not reboot. It is the same row [docs/design/allocation-and-backpressure.md](../../docs/design/allocation-and-backpressure.md) §"Where the rule is not met today" names; what this table adds is *why it is in this component's archive*.

| Site | Code | Provoked by | In this component because |
| ---- | ---- | ----------- | ------------------------- |
| `try_reserve` on `-fno-exceptions` (#923, #850) | `core/include/libtracer/mem_heap.hpp:try_grow` — `try_grow` catches the container's own allocation failure on a hosted build; **this component is not one**, so IDF's `-fno-exceptions` build keeps the probe-then-commit fallback | anything concurrent — and single-core is not single-threaded: a FreeRTOS context switch between the probe's free and the `reserve` opens the window. Every `try_*` helper inherits it on this profile | header-only, reached from the graph and every transport |

Two rows used to sit above it. The CAN egress window table went in #1110, which removed it for every build, CAN on or off, by deleting the window vector rather than bounding it. The peer-driven label-table binds of #603 defect 1 went with the label tables themselves (#1951): no peer frame binds router state any more. The one that remains is structural until the rest of the `try_*` sites move to the same seam.

## Security posture

**Unsafe by default — but "by default" is the operative word, not "unavailable".** The distinction the previous wording erased:

- **ACL enforcement ships and this component compiles it in.** `core/include/libtracer/security_acl.hpp` is real: `graph_t::acl_allows` gates the two rights, READ and WRITE (RFC-0036; `core/src/graph.cpp:graph_t::acl_judge` behind the inline presence test of `graph_t::acl_allows`, called at `core/src/graph.cpp:return acl_allows(v.get(), caller, right);`, `core/src/graph.cpp:else if (!acl_allows(parent, caller, acl_right_t::WRITE))`, `core/src/graph.cpp:graph_t::read(vertex_handle_t vh, std::string_view caller,` and the write paths), and the component builds against the MCU profile `allow_only_policy_t` — core's default binding (`core/include/libtracer/config.hpp:default_config_t::acl_policy_t`), which the component's override fragment inherits rather than restating — first-match-per-bit ALLOW, DENY rejected at parse time, no full-ACL Kconfig yet. See [docs/modules/security-acl.md](../../docs/modules/security-acl.md).
- **It is OFF until you turn it on.** `acl_allows` returns `true` immediately when no `subject_lookup` hook is installed (`core/include/libtracer/graph.hpp:if (!subject_lookup_.installed()) return true;`), returns `true` for the EMPTY caller context (a local API call — settled *before* the resolver is consulted, #905), and returns `true` when no ancestor up the chain bears an ACE — *open by default*, by design. A node is enforced only once the host installs `graph_hooks_t::subject_lookup` **and** writes `:acl` ACEs. What it does **not** do any more is treat an unresolvable caller as trusted: the resolver's `std::expected` error arm is a **deny**, so a resolver that cannot name a peer refuses it at every gate rather than trusting it as the owner. Nor may your resolver return `EVERYONE@`: that spelling is the wildcard subject and is reserved against the resolver's output (#908), so a resolver that hands it back names no principal and the caller is refused — a pass-through of caller-supplied identity cannot mint a peer that impersonates the wildcard.
- **Link security does not exist here.** No TLS/DTLS/PSK module is compiled into this component: the udp/tcp/ws listeners the full-node profile opens are **plaintext and unauthenticated**, and QUIC (the one transport with TLS 1.3, ADR-0043) is a separate `libtracer_quic` target that this component does not build. Do not expose the listeners beyond a trusted LAN.

So: ACL is an opt-in you can turn on today; transport security is genuinely absent and still post-MVP.

## Status

**Built in CI** ([`.github/workflows/esp-idf.yml`](../../.github/workflows/esp-idf.yml)):

- `inprocess_mirror` (P0 profile) — builds for **esp32c6** + **esp32c3**.
- `full_node` (full-node profile, #183) — builds for **esp32c6** + **esp32c3**, including the TWAI link; the footprint steps publish the component-size table to the job step summary, and upload the `footprint-<target>` JSON artifact — tracked, not gated (see [Memory budget](#memory-budget-measured-per-ci-run)).
- `full_node` — builds **and runs** for the **`linux`** target: device node + host peer over real datagrams, read/subscribe/latch/fan-out/await end to end (the runtime proof CI can give without silicon).
- `host_smoke` — builds and runs for the **`linux`** target (the host_test path).

On-silicon runtime validation (Wi-Fi FWD e2e, TWAI on a real bus, conformance vectors on-target, footprint soak) is the maintainer's hardware checklist on [#183](https://github.com/avatarsd-llc/libtracer/issues/183). Report build issues there.
