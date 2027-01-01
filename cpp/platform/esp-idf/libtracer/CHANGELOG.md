# Changelog — libtracer ESP-IDF component

Notable behavior changes of the `cpp/integrations/esp-idf/libtracer` component (the
ESP-IDF packaging of the `cpp/core/` reference implementation plus the chip-native
platform links: `esp_ws_client_link_t`, `twai_link_t`), per
[CLAUDE.md](../../../../CLAUDE.md). The core C++ API itself is tracked in
[cpp/core/CHANGELOG.md](../../../core/CHANGELOG.md).

The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

## [0.25.1] — 2027-01-01

### Added

- **`CONFIG_LIBTRACER_WS_SEAL` (#2296, the Noise link over a WebSocket)**: compiles the seam
  `noise_ws_link_t` needs into the WebSocket client and server. Off by
  default. Binds `config_t::kWsSeal`.
- **`CONFIG_LIBTRACER_IRAM_HOT_PATH` places the hot path in IRAM (#3288).** Off by default, and a
  build with it off is unchanged. On, linker fragments in the component's `iram/` folder place
  up to three groups, each with its own option and each off by default: the write path and the
  fan-out (`CONFIG_LIBTRACER_IRAM_DELIVERY`, about 5 KB on esp32c6), the UDP link's send and
  receive (`CONFIG_LIBTRACER_IRAM_UDP`, about 1.7 KB) and a received frame addressed to this node
  (`CONFIG_LIBTRACER_IRAM_ROUTER`, about 19 KB, which needs the delivery group). Whether a group
  becomes a default is decided on #3288 from cycle counts measured on an ESP32-C6 board. Only the
  named functions move; one they call that no group names still runs from flash. It costs RAM,
  so measure your own image with it on and off. The
  Noise link is a header-only template compiled into the application, which no group places.
- **`CONFIG_LIBTRACER_WS_SERVER_BUSY_UPGRADE` (#3414, close code for a busy refusal)**: an
  upgrade past `ws_server_config_t::max_sockets` gets its 101 and a CLOSE of 1013 in place of
  the busy response. Off by default. Binds `config_t::kWsBusyUpgrade`.
- **The `random` seam on a chip (#3442, masking-key seed from a seam)**:
  `libtracer/platform/random.hpp` answers `tr::random_fill` with `esp_fill_random`, and the
  WebSocket client seeds its masking keys through it in place of `getrandom`.

### Changed

- **Three FreeRTOS files move to the shared `freertos` block (#3262, the stm32-freertos
  platform).** `<libtracer/platform/critical_guard.hpp>`, `<libtracer/platform/critical_pool.hpp>`
  and `static_thread.cpp` are now under `cpp/platform/blocks/freertos/`. Include names, types and
  behaviour are the same; the component compiles the same sources.
- **`CONFIG_LIBTRACER_LINK_IO_BYTES` splits its pool between the size classes at build time
  (#3505, link I/O pool size classes).** No class of draws can starve another any more: 4096
  gives 2 blocks each of 1024, 512, 256 and 128 B and 4 of 64 B, and a draw wider than the
  largest class (a quarter of the pool, at most 4 KiB) is refused and counted. The option
  still defaults to 0 (off).

## [0.25.0] — 2026-12-30

### Added

- **`CONFIG_LIBTRACER_INLINE_SYNC` binds the single-executor sync policy (#2596, inline sync
  policy).** For a build where one task runs all libtracer work, this option binds
  `tr::inline_sync_t` instead of `tr::static_sync_t`. Every mutex, shared mutex and
  condition variable libtracer holds then becomes an empty type, which removes each vertex lock
  stripe's and park stripe's FreeRTOS mutex. A drain or contention wait that would block stops
  the program, and `graph_t::await` answers `TIMEOUT` at once instead of waiting. With the option on, `CONFIG_LIBTRACER_PARK_STRIPES` may be 0, which is its default
  there. The option is off by default. A second task or ISR that calls into libtracer, such as
  a TWAI link's receive task, is a data race under it.
- **A built-in socket link on a node with no wait module answers `TYPE_MISMATCH` (#2596).** A
  chip runs no link thread, so the udp, tcp and ws factories now refuse such a link before they
  open a socket, naming the cause, where they answered `TRANSPORT_DOWN` for an inert link.

### Changed

- **PSA key slots are sized per link and per handshake (#3336, Noise identity patterns).** The
  `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` help sizes `MBEDTLS_PSA_KEY_SLOT_COUNT` as 1 per node static
  key, 2 per Noise link and 2 per handshake that may run at once, in place of 6 per link. The
  `noise_link` and `delivery_bench` examples' tables go from 14 slots to 10, about 272 B less
  `.bss` on an ESP32-C6.
- **`twai_link_t` is refused on a build bound to `reclaim_strict_t` (#3384, no TWAI dispatch
  task under strict reclaim).** The link delivers only on its own dispatch task, and that
  policy rules out a second thread inside a dispatch frame: a plane torn down while the task
  delivers would free the receiver under it. On such a build the constructor brings nothing up
  (`ok()` false: no controller, no queue, no task). The component binds `reclaim_qsbr_t`, as
  the policy's own precondition (no preemption) requires on FreeRTOS, so no build of this
  component changes.

### Breaking

- **On a chip every socket link waits on the application's wait module, on lwIP's own socket
  callbacks, and no link runs a task of its own (#2148, wait adapter on lwIP callbacks).** The
  wait module's lwIP adapter, `wait_lwip.cpp`, replaces the `select(2)` one: lwIP's event
  callback on each attached socket only marks it pending and gives one doorbell, a binary
  semaphore on the driving task's stack, to the task that drives the module, where the read,
  decode and delivery run. An inbound burst wakes that task once, and send room nobody waits
  on wakes nobody. The doorbell is no longer a loopback datagram socket, so the module holds no
  lwIP socket and the component no longer requires `CONFIG_LWIP_NETIF_LOOPBACK` (an app that
  talks to `127.0.0.1` still sets it). **A UDP, TCP or WebSocket link given no wait module is
  refused on a chip** (its `ok()` is false, a creator-endpoint SPEC answers as for any link
  that did not come up): the thread-per-link fallback is gone there, and with it the 12,288 B
  task stack each such link took at full_node's pthread default. **Migration:** construct one
  `tr::net::wait_module_t`, pass it as the `wait` of `transport_vertex_t` (for SPEC-created
  links) or of each link's config, and drive it from a task of the application's with
  `run()` or `run_once(timeout_ms)`. `recv_stack` has no effect on a chip. The `linux` target
  keeps the fallback.
  **The PlatformIO package compiles a wait adapter on `espressif32` only:** the lwIP adapter
  needs lwIP's sockets and FreeRTOS, and the `select(2)` adapter that other platforms compiled
  is removed, so a PlatformIO build for another platform has no wait module and its socket
  links do not link. Build socket links with the ESP-IDF component, PlatformIO on
  `espressif32`, or core's CMake on a Linux host.
- **`esp_ws_client_link_t` is removed; a chip target dials WebSocket with core's
  `ws_client_transport_t` on lwIP's sockets (#2816, one WebSocket dialer).** With
  `CONFIG_LIBTRACER_WS_CLIENT=y` (the default) every target registers the built-in `ws_dial`
  kind, so a creator-endpoint SPEC that dials `kind=ws` builds the client from the catalog.
  **`CONFIG_LIBTRACER_TRANSPORT_WS` is renamed `CONFIG_LIBTRACER_WS_CLIENT` and selects the
  client only, and `CONFIG_LIBTRACER_WS_SERVER` stands alone: it no longer depends on the
  client option, on the `linux` target too.** A server-only build sets
  `CONFIG_LIBTRACER_WS_CLIENT=n` and `CONFIG_LIBTRACER_WS_SERVER=y`; a `linux` build that serves
  WebSocket now sets `CONFIG_LIBTRACER_WS_SERVER=y`. The client runs
  on the stream endpoint every socket transport shares: given the node's `wait_module_t`
  (`ws_client_config_t::wait`) it owns no task, and without one it runs on a thread of its own.
  A send never waits: a frame the socket cannot take waits in the connection's egress, past
  whose bound it is a counted drop, and PONG and CLOSE replies go through the egress's control
  lane. The client dials `ws://` only, as the removed link did. The component no longer
  requires `tcp_transport`. `libtracer_esp/link_stats.hpp` (`link_counters_t`,
  `kLinkTrafficStats`) is removed with it. **A ws DIAL no longer re-dials by itself; enable
  `CONFIG_LIBTRACER_SELF_HEAL_LINKS` for automatic re-dial.** Under it a re-dialled link keeps
  its drop counts. The `dropped_tx_cause` noun the removed link published is not carried yet.
  **Migration**, one line per member:
  - `esp_ws_client_link_t(host, port, config)`: `ws_client_transport_t(host, port,
    ws_client_config_t{.memory, .max_frame, .wait, .max_handshake})`, or a `kind=ws` DIAL SPEC.
    `host` is an IPv4 literal.
  - `esp_ws_client_config_t::ws_path` and `handshake_headers`: no counterpart; the client asks
    for `/` with no extra headers.
  - `rx_bytes` / `tx_bytes` and `rx_capacity()` / `tx_capacity()`: `max_frame` and
    `effective_max_frame()`. A waiting frame is bounded by the egress's lane rings and budget.
  - `recv_stack`: `ws_client_config_t::recv_stack`, used only without a wait module.
  - `memory`: `ws_client_config_t::memory`; `memory.rx` is the receive source (never null).
  - `stats()`, `tx_held_bytes()`, `timing()`: `drop_stats()`, `frozen_closed()`, `stalled_tx()`.
  - `sweep(now, deadline)`: `ws_client_transport_t::sweep(now, deadline)`, on the application's
    clock; it closes a frozen connection and abandons a dial that moved nothing.
  - `CONFIG_LIBTRACER_WS_CLIENT_READ_TIMEOUT_MS`, `_POLL_MS`, `_RECONNECT_BACKOFF_MS`,
    `_DIAL_STATS` and `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` are removed: the client has no
    receive loop to pace, and the re-dial backoff is the self-heal engine's `backoff_ms`.

### Changed (breaking)

- **An opt-in link I/O pool carved off the arena, and TWAI queues on `memory.state` (#3093, link
  I/O source).** New `CONFIG_LIBTRACER_LINK_IO_BYTES` binds `config_t::kLinkIoBytes`. It
  defaults to 0 (off), where `tr::mem::io_source()`, every link's default `io` store, is the
  arena's net sub-pool as before. A nonzero value (a multiple of 64) comes off the front of the
  `CONFIG_LIBTRACER_ARENA_BYTES` arena, so `.bss` does not grow but the default root has that
  much less. **What enabling it means today:** a frame needs one block, so the largest class is
  the per-frame ceiling; a draw beyond it is refused, the frame dropped and counted in
  `dropped_tx` and `io_source().stats().refused`. Blocks never merge across classes, so once
  the region is carved a draw of another class is refused even with every block free, and a
  WebSocket client's large sends drop. The TWAI link's TX pool and RX queue are held for the
  link's life, so they now come from `memory.state` instead of `memory.io`. The `full_node`
  example names no egress source and prints `link io: <peak>/<pool bytes> B peak, <n> refused`,
  failing its self-proof on a refusal only when the pool is on. **Migration:** a TWAI link given
  its own `memory.io` passes that store as `memory.state`.
- **The component lives at `cpp/integrations/esp-idf/libtracer/` (#3250, top-level folders per
  implementation).** A project that consumes the component in place from a checkout points
  `EXTRA_COMPONENT_DIRS` at the new path; the registry package is unchanged.
- **The component's headers include core as `<libtracer/core/...>` (#3251, graph, mem and wire
  as one module).** The core headers the component's own public headers name moved under
  `libtracer/core/`, so an application that includes them directly spells
  `<libtracer/core/graph.hpp>` and the like. The component's `libtracer_esp/...` headers keep
  their names.
- **The shared link headers are included as `<libtracer/common/...>` (#3252, links/common: link
  vertex, self-heal, egress, ingress and framers).** The connection vertex, self-heal, egress,
  ingress, framer, transport factory and connection spec headers moved under
  `libtracer/common/`, so an application spells `<libtracer/common/transport_vertex.hpp>` and the
  like. The component compiles them from the repository's `cpp/links/common/`, and the published
  archive vendors that folder beside `core/`.
- **The seam headers come from the platform blocks (#3253, seam contract, platform blocks and the
  linux platform).** Core and the shared link headers include the platform's seams by the names
  `libtracer/platform/{sync,thread_id,socket,wait}.hpp`. The component composes them from the
  repository's `cpp/platform/blocks/`: the std block's `sync`, the FreeRTOS block's `thread_id`
  (the running task's handle) and the posix-sockets block's `socket` and `wait`, which lwIP
  answers on a chip; the socket endpoint, the socket write and the select wait compile from the
  posix-sockets and lwip-sockets blocks. An application spells `<libtracer/platform/wait.hpp>`
  for `<libtracer/core/wait.hpp>` and `<libtracer/platform/thread_id.hpp>` for
  `<libtracer/thread_id.hpp>`; with `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` the PSA backend is the
  psa-crypto block's `<libtracer/platform/crypto.hpp>`. The published archive vendors
  `platform/blocks` beside `core/`.
- **The link headers move into their modules (#3254, link modules: tcp, udp, ws, http, can and
  noise).** The component takes each link from its own folder, `links/<module>/`, and puts every
  module's headers on its include path: an application spells `<libtracer/tcp/transport_tcp.hpp>`,
  `<libtracer/udp/transport_udp.hpp>`, `<libtracer/ws/transport_ws.hpp>`,
  `<libtracer/http/http_responder.hpp>`, `<libtracer/can/transport_can.hpp>` and
  `<libtracer/noise/security_noise.hpp>` where it spelled the flat `<libtracer/...>` names. The
  WebSocket client or server compiles the HTTP responder beside it, as before. The published
  archive vendors `links/` beside `core/`.
- **The component is the esp-idf platform, in `cpp/platform/esp-idf/` (#3256, the esp-idf
  platform: lwIP, FreeRTOS, TWAI and PSA blocks).** The component lives at
  `cpp/platform/esp-idf/libtracer/` and selects `LIBTRACER_PLATFORM=esp-idf`, which composes its
  seams from the platform blocks: on a chip the FreeRTOS block's `sync` and `thread_id`, lwIP's
  sockets and wait, TWAI for `bus` and PSA Crypto for Noise; on the `linux` target the linux
  platform's `sync` and `thread_id`, epoll and SocketCAN. A project that consumes the component
  in place points `EXTRA_COMPONENT_DIRS` at the new path; the registry package keeps its name.
  The `tr::esp::` namespace is gone and the `libtracer_esp/` header folder with it, with no
  forwarding headers: `tr::esp::static_sync_t` (and its mutex, shared mutex and condition
  variable) becomes `tr::static_sync_t` in the FreeRTOS block's `<libtracer/platform/sync.hpp>`;
  `tr::esp::critical_guard_t` becomes `tr::critical_guard_t` in
  `<libtracer/platform/critical_guard.hpp>`; `tr::esp::critical_pool_t` becomes
  `tr::mem::critical_pool_t` in `<libtracer/platform/critical_pool.hpp>`; and the TWAI link is
  the platform's twai module, `<libtracer/twai/twai_link.hpp>`, with the always-off SocketCAN stub
  (now the `socketcan-stub` block) the CAN module's config factory names on a chip. The unused
  `libtracer_esp/fixed_array.hpp` and the `<poll.h>` compatibility header (no source includes
  `<poll.h>` any more) are deleted. ESPHome and the PlatformIO package move under the platform
  folder too (`cpp/platform/esp-idf/esphome/`, `cpp/platform/esp-idf/platformio/`); the
  PlatformIO manifest is no longer at the repository root, and both registry packages are staged
  and published from the platform folder (`tools/stage_esp_packages.sh`). **Migration:** a
  PlatformIO `lib_deps` entry that names the repository's git URL no longer resolves, because the
  manifest is not at the root; depend on the registry package `libtracer`, or stage and pack the
  folder yourself (`tools/stage_esp_packages.sh platformio`, then `pio pkg pack
  cpp/platform/esp-idf/platformio`) and depend on the tarball. On `espressif32` a link's thread
  is the same static FreeRTOS task as before, now compiled from the esp-idf platform. The seam contract
  suite builds for the chips and runs on the `linux` target
  (`cpp/platform/esp-idf/tests/seam_contract/`).
- **`CONFIG_LIBTRACER_THREAD_STACKS` derives its default from what the build compiles (#3309,
  thread-stack region sized for what still spawns).** It was 4, sized for the UDP listener's
  and the UDP dial's receive loops, the dial's link-liveness worker and one spare. Since #2148
  no socket link draws a task on a chip, and the self-heal engine owns no thread (#2304); the
  only library thread that still draws its stack from the region by default is the TWAI link's
  dispatch task, one per TWAI link. (A loopback channel's receive threads draw from the source
  the channel is built with, `tr::mem::net_source()` by default.) The default is now 1 when
  `CONFIG_LIBTRACER_TRANSPORT_CAN` compiles the TWAI link and 0 otherwise (0 on `linux` and
  with the heap root, as before). Each stack dropped gives back
  `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT` + 640 B of `.bss`. Measured on esp32c6: the
  `full_node` example, which compiles CAN but makes no TWAI link and now sets the count to 0,
  drops the component's static RAM from 86,991 B to 35,207 B (-51,784 B: the 4 x 12,928 B
  region, plus 72 B of the region's pool code that compiles out with it); the
  `transport_footprint` example (one TWAI link, now 1 stack at the 3,072 B IDF pthread default)
  drops from 50,206 B to 39,070 B (-11,136 B). **Migration:** an image that makes more than
  one TWAI link, or gives a TWAI link a `stack_size` above the pthread default, sets
  `CONFIG_LIBTRACER_THREAD_STACKS` to its own count (one per TWAI link, plus two per loopback
  channel it builds on `tr::mem::stack_source()`); an image that compiles CAN but makes no TWAI
  link may set it to 0. A refused spawn shows as a TWAI link that is not `receiving()` and in
  `tr::mem::stack_source().stats().refused`.
- **Noise link: XXpsk3 and IKpsk2 in place of NNpsk0 (#3336, Noise identity patterns,
  RFC-0038).** `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` also selects `CONFIG_MBEDTLS_SHA512_C`, which
  puts the node's ed25519 key in X25519 form. An app's PSA key-slot table needs one more slot per
  node static key (the sizing rule is in the `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` help). The `noise_link` example makes a first contact and then
  an IKpsk2 link-up, and `delivery_bench`'s Noise arm reports an `xxpsk3-handshake` and an
  `ikpsk2-handshake` row and each link's RAM at rest and at a handshake's peak.

## [0.24.1] — 2026-12-21

### Added

- **`CONFIG_LIBTRACER_INSTRUMENT_COUNTERS` binds `kInstrumentCounters` on an ESP image (#3185).**
  Off by default. A bench image turns it on to read `graph_t::target_canonical_resolves` and
  `graph_t::ancestor_walks` on the chip; the new `delivery_bench` example does, to show its
  measured deliveries never re-resolve their target. A shipped image leaves it off.
- **`CONFIG_LIBTRACER_WS_SERVER_REQUEST_WINDOW_MS` (#3199, WebSocket request window).** How
  long a WebSocket server connection may take to complete its opening request, in ms, judged
  through `ws_server_transport_t::sweep`; default 5000. Binds
  `tr::graph::config_t::kWsRequestWindow`. `CONFIG_LIBTRACER_WS_SERVER_AUTH_WINDOW_MS`
  bounds only a session that owes its credential.

### Removed

- **`CONFIG_LIBTRACER_SELF_HEAL_WORKER_STACK` is removed (#2304, self-heal without a worker
  thread).** The link-liveness engine owns no thread, so an engine-managed connection draws no
  task stack. Drop the option from `sdkconfig.defaults`.

## [0.24.0] — 2026-12-19

### Changed

- **`esp_ws_client_link_t` fires its link-state notifier with an up at every reconnect
  (#2835).** Ups and downs alternate. A notifier that only evicts ignores `up = true` and is
  unaffected.
- **The tcp dial no longer blocks the calling task (#2857).** The connect completes on the
  node's wait, `link_up()` and the link-state notifier's up follow it, and `ok()` means the dial
  started. A send made before the connect completes is dropped and counted. lwIP cannot shut a
  connect in flight down. A connect the application's `sweep(now, deadline)` abandons is closed
  for libtracer at once: the link-down is reported and later sends are dropped. The socket
  itself ends when lwIP's own connect retries (`TCP_SYNMAXRTX`) run out, and is closed then.
- **The WebSocket client's owning receive arm uses at most 6,624 B of `recv_loop`'s stack on
  esp32c6, up from 6,592 B (#2872).** A peer's composed read or `:children[]` listing now draws
  its walk tables from the receiving link's own source, and the terminus carries that source to
  the resolver. Size `recv_stack` with the extra 32 B when `memory.rx` is set; the borrowed arm
  is unchanged at 5,296 B.
- **The WebSocket client uses at most 5,376 B of `recv_loop`'s stack on the borrowed receive arm
  and 6,720 B on the owning arm on esp32c6, up from 5,296 B and 6,640 B (#3060).** A write now
  carries the registration generation it resolved down to the store, one more word in four frames
  of the delivery path. Size `recv_stack` with the extra 80 B.

### Fixed

- **The generated config binds core's `kCxxExceptions` from `CONFIG_COMPILER_CXX_EXCEPTIONS` (#3059)**,
  so with C++ exceptions off (the IDF default) `heap_source_t` draws from `malloc` /
  `aligned_alloc` / `free` and returns `nullptr` on exhaustion, as `heap_source_t` documents.
- **`esp_ws_client_link_t::link_up()` stays false once `shut_down()` has returned (#3109).** A
  dial that resolved just before the shutdown no longer publishes the connection after it, so
  `link_up()` and `stats().up` no longer read true for a moment until the receive loop ends.
- **tcp and udp connections deliver gathered frames on a chip (#3127).** A frame of more than
  one span (a tcp record, a kept value behind its head, a gathered udp datagram) was refused
  by lwIP's `sendmsg` and dropped. A chip target now compiles core's lwIP socket write, which
  passes `sendmsg` only the flags lwIP takes.

### Breaking

- **`httpd_ws_link_t` is removed; core's `ws_server_transport_t` serves WebSocket on lwIP
  (#2152, own WebSocket server on lwIP).** With `CONFIG_LIBTRACER_WS_SERVER=y` a chip target
  compiles core's server, registered as the built-in `ws_listen` kind. Given the node's
  `wait_module_t` (`ws_server_config_t::wait`) it owns no task: the application's task runs the
  module, and lwIP's own socket events wake its `select()`. The component no longer requires
  `esp_http_server`, and `CONFIG_LIBTRACER_WS_SERVER` no longer selects `HTTPD_WS_SUPPORT` or the
  bus tier. **The server has no TLS: link security is Noise inside WebSocket (#2296).**
  `CONFIG_LIBTRACER_WS_SERVER_RX_DRAIN_FRAMES` and `_RX_DRAIN_BYTES` are removed.
  **Migration**, one line per member:
  - The esp_http_server instance: the application's own pages and OTA move to
    `ws_server_config_t::http` (`ws_http_seam_t`), which receives every request on the WebSocket
    port that is not an upgrade, with its socket and the bytes read so far.
  - `set_admission_cb` / `set_admission_verdict_cb`: `ws_server_config_t::admission`, whose hook
    receives the socket and the request's bytes in place of `httpd_req_t*` and answers
    `ws_admission_t` (`REFUSE`, `ADMIT`, `ADMIT_AUTHENTICATED`, `REFUSE_AFTER_UPGRADE`).
    `httpd_ws_config_t::refusal_close_code` is `ws_admission_seam_t::refusal_close_code`
    (default 1013); `refusal_close_reason` is
    `ws_admission_seam_t::refusal_close_reason` (at most 123 bytes).
  - `set_auth_cb`: `ws_server_config_t::auth`; `auth_result_t` / `auth_verdict_t` are
    `ws_auth_result_t` / `ws_auth_verdict_t` with the same members and verdicts.
    `kCloseAuthFailed` (4401), `kCloseAuthTimeout` (4408) and `kMaxSubjectChars` (127) keep their
    values on `ws_server_transport_t`; a `close_peer` sends `kCloseRevoked` (4403).
  - `sweep(now, deadline)`: `ws_server_transport_t::sweep(now, deadline)`. **Call it from a
    periodic loop of the application's own**, from any task: it takes the server's peer lock and
    writes its close codes through each session's egress, which accepts any sender. `now` is
    the caller's clock; the auth window is the compile-time `config_t::kWsAuthWindow` in the
    same units (`CONFIG_LIBTRACER_WS_SERVER_AUTH_WINDOW_MS`, default 10 000, 10 s), and `deadline` is `now` minus the caller's
    own frozen-peer window, judged apart. Every half auth window is enough: every 5 s at the
    default. One call closes each pending session first stamped more than the auth window
    before `now`, counted in `stats().auth_expired`: a connection that has not completed its
    opening request with no response, and one upgraded with no credential yet with close
    4408; and, by the frozen-peer rule every stream transport's `sweep`
    applies, each served session that owed a direction and moved no byte in it since its record
    fell below `deadline`, counted in `frozen_closed()`. A served session that owes nothing is
    never closed. Without the call no pending session is ever closed.
  - `flush_held`: none. A held frame is written when the socket turns writable, on the server's
    driving task.
  - `enumerate_peers`, `enumerate_peer_stats`, `close_peer`, `peer_link`, `peer_subject`,
    `drop_stats`: same names on `ws_server_transport_t`. `peer_stats_t::endpoint_str` and
    `subject` keep their meaning (`subject` is the session's name when no credential bound one).
    `peer_stats_t::c` (`link_counters_t`) becomes flat fields of `peer_stats_t`: `c.rx_frames`,
    `c.rx_bytes`, `c.tx_frames`, `c.tx_bytes` keep their names (`tx_*` count the frames the
    session's egress took, framing included), `c.rx_drops` is `rx_drops`, `c.tx_drops` is
    `tx_drops`. `c.last_rx_us` and `c.connected_at_us` have no counterpart: they read a clock.
    `c.tx_conflated` and `c.tx_queue_peak` have no counterpart: the egress conflates per lane
    and keeps no per-session queue peak.
  - `stats()`: `ws_server_transport_t::stats()` answers `peers_refused`, `auth_rejected`,
    `auth_expired` and `rx_dropped_oversize`; the shed-frame counters are `drop_stats()`, and the
    frames lost at close are `stats().lost`, `cut_frame` and `socket_error`. The remaining fields (`enqueue_drops`,
    `tx_conflated`, `tx_large_*`, `tx_send_failed`, `rx_drain_waits` and the rest) counted the
    removed link's own queue and buffers and have no counterpart.
  - `tx_large_in_use`: `tx_slots_busy()`, the sessions whose egress holds a frame the socket
    has not taken. `tx_large_slot_capacity`: `tx_slot_capacity()`, the session cap
    (`max_peers()`), since each session's egress is its own transmit slot.
  - `tx_large_bytes`, `tx_inline_bytes`, `peer_tx_bytes`, `rx_scratch_bytes`, `buffer_bytes` and
    `httpd_ws_config_t::tx_large`, `tx_inline_bytes`, `rx_scratch_bytes`, `send_timeout_ms`:
    none. The server keeps no transmit buffer pool: a frame that cannot be written at once
    waits in its session's own egress, and that session's reads pause until it is written.
  - `kMaxPendingHandshakes` / `kMaxPreauthenticated`: none. A pending session holds one of
    `max_peers` slots, and the deadline closes it.
  - `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS` now covers `esp_ws_client_link_t` only.
- **`link_counters_t::tx_conflated` is removed (#2152).** Its one writer was the removed
  `httpd_ws_link_t`; the client link never wrote it.
  **Migration:** drop the read; a server's displaced frames are in `drop_stats()`.

- **The graph's retire park is bounded by `CONFIG_LIBTRACER_PARK_ENTRIES` (default 64), which
  binds core's `kParkEntries` (#3059).** The bound is counted in slots: a point-to-point
  connection holds 1, a bus connection 2, each declared module's creator endpoint 2, and a
  retired value seam 1 until `graph_t::collect()`. Past it a connection create or a seam-bearing
  retirement answers `BACKPRESSURE`, counted in `graph_t::reclaim_refusals()`; nothing is
  evicted. One slot is 12 B, drawn from the graph's table source as the park fills.
  **Migration:** at the default of 64 with one declared module, a node keeps at most 62
  point-to-point or 31 bus connections live at once. A node that needs more raises
  `CONFIG_LIBTRACER_PARK_ENTRIES`. A retirement can answer `BACKPRESSURE` while other threads
  are inside frames, even when the application calls `collect()` every cycle, because an entry
  is freed only once those frames have ended: retry after a later `collect()`, or raise
  `CONFIG_LIBTRACER_PARK_ENTRIES`.
- **With `CONFIG_LIBTRACER_DEFAULT_ROOT_HEAP`, a received frame's segment is bounded by
  `CONFIG_LIBTRACER_RX_MAX_SEGMENT` (default 32 KiB) (#3066).** The new option binds core's
  `kRxMaxSegment`, this receiver's capacity on the default rx backend. A frame above it is a
  resource refusal and the peer is not told: a TCP link reads it past and counts it in
  `dropped_rx`, a UDP link refuses the datagram whole and counts it in `malformed_rx`, and a
  WebSocket link counts the frame in `malformed_rx` and fails the connection: a WebSocket peer
  that sends a frame over the bound has its connection closed; #3069 tracks shedding such a frame
  as TCP does.
  The arena-rooted default is unchanged. **Migration:** raise `CONFIG_LIBTRACER_RX_MAX_SEGMENT`
  to receive larger frames.
- **A WebSocket server session not yet admitted assembles at most 4 KiB per message (#3067).**
  A session before admission carries only its credential, so until the auth hook admits a
  session, `ws_server_transport_t` holds each of its messages to
  `CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE` bytes (default 4096, range 256 to 32768),
  judged off the frame header before any receive buffer is drawn for it. Past the bound the
  frame is counted in `stats().rx_dropped_oversize` and the session closes. An admitted session
  is held to the per-frame cap. The library's own largest message before admission is the
  58-byte first Noise handshake message, and a dialer's token rides the opening request header,
  so only an application credential sent in frames is affected. **Migration:** if your auth
  hook's credential is larger than 4 KiB, raise `CONFIG_LIBTRACER_WS_SERVER_PENDING_MAX_MESSAGE`
  (or bind `config_t::kWsPendingMaxMessage`) to fit it.

## [0.23.0] — 2026-11-27

### Added

- **Both WS links report each peer's TX queue peak (#2464).** `link_counters_t::tx_queue_peak`
  is the most frames that waited for that peer at once since its connection opened; it is
  never reset and never lowered while the connection lives, so a saturation pass reads it
  before and after a ramp. `httpd_ws_link_t` publishes it per peer through
  `enumerate_peer_stats` (its cap is `kTxWaitDepth`), and `esp_ws_client_link_t` through
  `stats().c`, where `stats_t::tx_queue_peak_bytes` adds the byte peak of its `tx_bytes`
  budget. It is in every image, not behind `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS`, and costs
  no lock and no clock read: the server raises it under the peer's queue lock where the
  waiting frames are already counted, the client on the budget draw. Neither
  `link_counters_t` (it fills padding) nor the server session slot grows; the client link
  object grows by 12 bytes.
- **An application can bind the router's frame observer (#2595).** Set
  `LIBTRACER_FRAME_OBSERVER_HEADER` (the header that defines it) and
  `LIBTRACER_FRAME_OBSERVER_TYPE` (its type) in the project's `CMakeLists.txt` before
  `project()`, and the generated `libtracer/config_override.hpp` includes that header by its
  absolute path and binds `config_t::frame_observer_t` (#2580) to the type. Before this the
  generated `esp_config_t` had no slot for it, and an application's own override fragment would
  have been a second definition. Unset, the generated config is unchanged. Requested by a
  downstream ESP32-C6 consumer. `examples/full_node` binds a counting observer and checks that
  it saw frames.
- **`httpd_ws_link_t` counts READs per session for the core READ budget (#2774).** Each slot
  keeps its own READ tally, and the link answers the new `transport_t::inbound_tally()` with the
  delivering session's slot on either `peer_named` setting, so a build that turns
  `kReadBudget` on refuses one browser tab's READ burst without refusing another tab. It now
  records the in-flight handle (`inbound_peer()`) on a peer-named link too. With the budget off
  (the default), no byte and no behaviour changes.
- **`CONFIG_LIBTRACER_READ_BUDGET`, a menuconfig knob for the per-session READ budget (#2865).**
  An `int` from 0 to 254, default 0, generated into `libtracer/core/config.hpp` as `kReadBudget`
  (#2774), so a build turns the budget on from menuconfig instead of carrying a hand-written
  config override. The default 0 keeps the budget compiled away: a default image is
  byte-identical to before.

### Changed

- **`httpd_ws_link_t` reassembles with core's `ws_assembler_t`
  ([#2483](https://github.com/avatarsd-llc/libtracer/issues/2483)).** Each fragment is received
  straight into a segment (from `memory.rx` on an owning link, from `memory.state` on a
  borrowed one) and chained, so a fragmented message on an owning link reaches the rope sink
  with no copy (it used to take two). A borrowed link, and a fragmented credential, copy the
  completed message once, as before. Two behaviours change with it:
  - fragments whose charged cost passes the 32 KiB cap now close the session, as one over-cap
    frame does and as core does, counted on `rx_dropped_oversize` (they used to drop the
    message and keep the session);
  - each fragment is charged its real cost, `ws_assembler_t::kFragmentCost` (about 60 B on
    esp32c6), not 2 B, so a message cut into a few hundred fragments is refused.
  The private copy buffer, the duplicate WS header encoder and the copy-into-pool step are
  deleted.
- **`tr::esp::static_condvar_t` waits are untimed only; `wait_for` is removed (#2632).** The
  condition variable #2454 added took a tick-timeout `wait_for`, and #2579 and #2337 removed its
  last callers: libtracer reads no clock, so a deadline is the application's, driven through its
  `now`. `wait` and the predicate `wait` are unchanged. A waiter now returns only after a notify
  has given its semaphore. A take that `xTaskAbortDelay` ends early is retried, so the record no
  longer carries a `linked` flag.
- **`tr::esp::static_mutex_t::lock()` retries a take that `xTaskAbortDelay` ends early
  (#2634).** IDF enables `xTaskAbortDelay`, which can end even a `portMAX_DELAY` semaphore take.
  `lock()` now returns only once it holds the mutex, as `static_condvar_t`'s wait does (#2632).
- **The WS client link's send-side drops survive a reconnect, and say why (#2788).**
  `esp_ws_client_link_t` counted outbound drops in a per-connection counter it reset at every
  handshake, so the drops that preceded a connection loss vanished with it. They are now counted
  in the link's drop tally, never reset: `stats().c.tx_drops` and `drop_stats().dropped_tx` are
  one number, counted since the link was constructed, like `c.rx_drops` already was.
  The link's `kind_stats()` publishes `dropped_tx_cause` in `:stats.link.<child>`, naming the last
  drop's cause: `OVERSIZE` (past `tx_bytes`), `LINK_DOWN` (no connection, or it went down with
  the frame still waiting) or `SHED` (a full lane ring, the `tx_bytes` budget, or a refused
  `memory.io` block). No write waits since #2787, so there is no write-timeout cause. The link
  is 4 bytes larger on 32-bit targets (the cause byte, padded), and a send that loses nothing no
  longer takes an atomic add.
- **`recv_stack` states how much of the receive task's stack libtracer uses (#2879).** The doc
  on `esp_ws_client_config_t::recv_stack` now gives libtracer's own measured worst-case use of
  the calling task's stack on `recv_loop`, per delivery arm: 5,296 B borrowed (`memory.rx`
  unset) and 6,592 B owning (`memory.rx` set) on esp32c6, branch writes included, as measured
  by `tools/esp_stack_gate.py`. The platform's frames and an application handler's or
  subscriber's own frames come on top.
- **`httpd_ws_link_t`: a quiet session is no longer charged for another session's frames (#2891).**
  Every frame the link writes is now one `sendmsg`, header and payload together, so a small reply
  is one TCP segment instead of two. The Nagle switch a flooding drain used to apply is gone: under
  load from other sessions it was handed to whichever session was read last, quiet ones included,
  and each of their replies then waited for a delayed ACK. The ADR-0085 drain budget is now counted
  per session: a session waits for its core to idle only once it has read its share of the budget
  (the budget divided among the sessions that read in the drain), once the in-call replies written
  to it reach half lwIP's segment queue or a quarter of its send buffer, or once the whole drain
  reaches twice the budget. A drain therefore reads at most min(budget x H_N, 2 x budget) plus one
  frame per session, where H_N = 1 + 1/2 + ... + 1/N for N sessions joining one after another; at
  the defaults that is about 0.58 s, inside the 1 s minimum task watchdog. A frame that arrives
  while the link is parked still waits for that park, which ends when the core idles.
  `CONFIG_LIBTRACER_WS_SERVER_RX_DRAIN_FRAMES` is now limited to 0–254 (it was 0–4096), because a
  session's drain count is one byte. With both budgets set, one count bounds frames and bytes
  together, so a drain of mixed frames can end slightly before either budget alone would end it;
  with the byte budget alone, every frame costs at least one unit.
- **Documentation only (#2899).** `esp_ws_client_link_t`'s egress notes no longer mention a
  stall verdict: the shared egress module has none, and a stalled write is counted, never a
  reason to close the connection.
- **An in-call reply is charged by its bytes or one segment, with no round-up (#2916).** The httpd
  WebSocket link charged each in-call reply one unit plus one per 180 B against a bound of 8, so a
  reply of 360–479 B cost 3 and a session parked a reply earlier than lwIP's limits require. A reply
  now costs the more of one segment's share and its bytes' share of the bound, in 6 B units at
  IDF's defaults: 200 B replies reach the segment half (8 per drain), 360–479 B replies reach four,
  and larger ones stop where their bytes reach a quarter of the send buffer (1440 B), as before.
  Raising lwIP's send buffer raises both halves.
- **`httpd_ws_link_t` keeps the base retained `send_to` in scope (#2923).** It overrides only the
  iovec `send_to`, and now declares `using transport_t::send_to;` so the retained overload
  `transport_t::send_to(to, head, value, lane)` stays callable on it.

### Fixed

- **No mutex or condition variable draws from the IDF heap any more (#2454).** On a chip target
  `std::mutex`, `std::condition_variable` and `std::shared_mutex` are pthread objects, and the
  IDF pthread layer took each one's record (and a mutex's FreeRTOS semaphore) from the heap,
  where the no-heap check could not see it. Every chip target now binds
  `tr::esp::static_sync_t` (`libtracer_esp/static_sync.hpp`) as `config_t::sync_t`: a mutex over
  a static FreeRTOS mutex (priority inheritance kept), a condition variable whose waiter sleeps
  on a binary semaphore on its own stack (as IDF's own condition wait already did), and a
  reader-preferring shared mutex. The component's own links use them too. The `linux` target
  keeps the standard primitives. `check_no_heap.py` now refuses every `pthread_mutex_*`,
  `pthread_cond_*` and `pthread_rwlock_*` call, every out-of-line `std::condition_variable`
  member, and `xQueueCreateMutex` / `xQueueCreateCountingSemaphore`.

  **The cost moves from the heap into the objects.** On esp32c6 a mutex is 84 B (a 4 B handle
  before), a condition variable 16 B (4 B) and a shared mutex 32 B (4 B), so every object holding
  one grows, wherever it lives:

  | type | before | after |
  | --- | ---: | ---: |
  | `graph_t` | 340 B | 584 B |
  | `fwd_router_t` | 180 B | 592 B |
  | `transport_vertex_t` | 128 B | 288 B |
  | `transport_vertex_t::endpoint_ctx_t` (from the table source) | 52 B | 144 B |
  | `link_index_t` | 44 B | 124 B |
  | `loopback_endpoint_t` | 72 B | 244 B |
  | `self_heal_link_t` | 200 B | 376 B |
  | `can_transport_t` | 368 B | 776 B |
  | `httpd_ws_link_t` | 912 B | 1,152 B |
  | `esp_ws_client_link_t` | 176 B | 432 B |
  | `twai_link_t` | 268 B | 428 B |

  An object drawn from a block source or the static arena now draws that much more from it, so
  a `CONFIG_LIBTRACER_ARENA_BYTES` sized tightly against the old footprint should be re-checked:
  `full_node` prints the default root's peak at bring-up (10,592 of 32,768 B on esp32c3 under
  QEMU). The process-wide tables are `.bss`: a vertex stripe is 92 B plus a 16 B condvar and a
  park stripe 100 B.

- **A single-core chip defaults to 4 vertex lock stripes, and the park table's size is a knob
  (#2454).** `CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES` now defaults to 4 under
  `CONFIG_FREERTOS_UNICORE` (16 otherwise), and the new `CONFIG_LIBTRACER_PARK_STRIPES` (default
  4 single-core, 8 otherwise) sizes `tr::park_wait`'s table (`default_config_t::kParkStripes`).
  On esp32c6 the three tables drop from 2,528 B to 832 B of static RAM (image `.bss` + `.data`
  477,642 B at 16/8, 475,946 B at 4/4). A collision on either table costs a spurious wake,
  never a lost one.
- **`esp_ws_client_link_t` accepts a handshake answer of up to 1024 bytes, and checks it
  strictly (#2515).** The block a dial reads the server's `101` into grows from 512 to 1024
  bytes, what `esp_transport_ws` defaulted to, so a server or proxy whose answer is 513–1024
  bytes connects again. It is still drawn from `memory.state` only for the dial, so no
  connection holds it. The answer must now carry status code `101` on its status line (not
  "101" anywhere), `Upgrade: websocket` and a `Connection` header with the `Upgrade` token
  (RFC 6455 §4.1), through core's `ws::upgrade_accepted`.
- **`httpd_ws_link_t` counts a frame its delivery slot could not hand up on
  `stats_t::rx_dropped_pool` (#2504).** A sink swapped to span-only between the link's
  `has_rope()` check and the delivery, with the rx pool refusing the materialize, used to drop
  the frame silently. A frame that reaches the slot with no sink (teardown) is counted there
  too, a rare second cause that says nothing about the pool's size (documented on
  `stats_t::rx_dropped_pool`).
- **`esp_ws_client_link_t` counts a message its delivery slot could not hand up on
  `drop_stats().dropped_rx` (#2504).** With a named `memory.rx` source and a span-only sink, a
  fragmented message whose materialize the source refused used to be dropped uncounted.
- **`esp_ws_client_link_t` follows core's reassembly rule (#2478).** A new BINARY frame that
  arrives while a fragmented message is open now starts a new message and drops the stale
  part, instead of having the stale bytes glued on in front of it; it also ends the discard
  of an oversized message instead of being swallowed by it. A TEXT frame is ignored, as core
  and `httpd_ws_link_t` ignore it, instead of being delivered as data. No new buffer: the
  fixed receive buffer stays the bound.
- **The WS client no longer links libstdc++'s 2 KB atomic-wait table (#2507).** Its teardown
  drain (#2338) and the shared egress module waited with `std::atomic::wait`, which put
  `std::__detail::__waiter_pool_base::_S_for::__w` (2,048 B) into `.bss` on esp32c6 in v0.22.0.
  Both now park through core's `tr::park_wait` / `tr::park_wake`; teardown still waits for
  every sender in flight, with no clock and no spin.
- **`CONFIG_LIBTRACER_NOISE_CRYPTO_PSA` works on ESP-IDF 5.5 (#2076).** The option now also selects
  `CONFIG_MBEDTLS_POLY1305_C`, which ChaCha20-Poly1305 depends on in ESP-IDF 5.5, and
  `CONFIG_MBEDTLS_HKDF_C`, which Noise's key derivation needs and 5.5 leaves off. Before, an image
  with the option on failed mbedTLS's config check there, and once past it every Noise link stayed
  inert because its PSK state could not be derived. ESP-IDF 6.0 has neither option and is
  unaffected. A new one-concept example, `examples/concepts/noise_link`, carries one request and its
  reply over two Noise links on esp32c6 and on the `linux` target.
- **The built-in `udp`, `tcp` and `ws` factories now get the transport vertex's egress store
  (#2439).** The component built its `register_builtin_transports` calls by hand, and those calls
  dropped the `egress_src` argument (#1287 added it to core's copies only). Every chip build, and a
  `linux`-target build with any transport turned off, therefore wired the process net pool into
  every link those factories built, whatever `egress_src` the `transport_vertex_t` was constructed
  with. A node that passed its own egress store, and set no node-wide `link_memory_t::io`, had it
  ignored. The dispatcher is now generated from core's one template, so the component passes the
  same arguments a core build does. The transports each build registers are unchanged. A node that
  passes no egress store sees no change.
- **ESP links follow the core teardown lifetime rules (#2751).** The WebSocket client's receive
  thread, the httpd handler and the TWAI receive task count as callback threads. A
  `shut_down` of the WebSocket client made on a callback thread only shuts down; the
  destructor joins its receive thread and releases the connection.
- **The WS client link no longer tears its connection down when the peer stops reading
  (#2787).** `esp_ws_client_link_t` used to treat a send that could not finish within the write
  timeout as a dead connection, so under load a peer whose TCP receive window filled lost every
  wire on the link. A frame is now one `send()` with `MSG_DONTWAIT` on the TCP socket: what the
  window will not take stays on the wire and leaves on the next send or the recv thread's next
  poll turn, and frames sent meanwhile wait in their lane's ring or are shed by its arm, counted
  in `stats().c.tx_drops`. No sending task waits on the peer, and the connection goes down only
  on a transport error the recv thread reads, the application's frozen-peer check, or teardown.
  `SO_SNDTIMEO` is no longer set on the dialled socket; `timing().write_timeout_ms` now bounds
  only the opening handshake's write. PONG and CLOSE replies ride the egress's control lane, so
  their frames are drawn from `memory.io` like a send's. An empty send now goes out as an empty
  message instead of being counted as a drop. Teardown no longer waits out a write.
- **`httpd_ws_link_t` answers a request to the session that sent it (#2911).** On a FLAT link
  (`peer_named` false), a reply, including a deferred `AWAIT` answered later, now goes to the
  WebSocket session that asked instead of to every session. A reply whose session has gone, or
  whose slot a later connection took, is dropped and counted as a send to a departed peer.

### Changed (breaking)

- **`esp_ws_client_link_t` frames its stream with core's WebSocket rules (#2484).** The link
  now runs its own RFC 6455 client handshake over `tcp_transport` and frames the byte stream
  with core's `ws_framing_t` and `ws_assembler_t`; it no longer depends on `esp_transport_ws`.
  - `link_config_t::rx_bytes` is now the receive cap, not the size of a fixed read buffer.
    A message over it (one frame, or fragments summed, each fragment charged its bytes plus
    one segment's cost) closes the connection, counted on `drop_stats().malformed_rx`, and the
    link re-dials; before, it was dropped and the connection kept. The cap also bounds control
    frames.
  - No per-connection read buffer: each frame body is drawn as one segment from
    `memory.rx` when set (owning delivery), otherwise from `memory.state`.
  - A frame the source refuses is shed and counted on `drop_stats().dropped_rx`; the link
    re-syncs at the next BINARY. A stray continuation frame is no longer counted.
- **`esp_ws_client_link_t::dropped_rx()` and `malformed_rx()` are removed (#2482).** The link
  keeps its counters in core's `drop_tally_t`, as core's transports now do. Read them as
  `drop_stats().dropped_rx` (also `stats().c.rx_drops`) and `drop_stats().malformed_rx`.
- **`httpd_ws_link_t::close_frozen_peers(now, deadline)` is now `sweep(now, deadline)`**, the
  one seam through which a link takes the application's clock
  ([#2481](https://github.com/avatarsd-llc/libtracer/issues/2481)). The frozen-peer verdict and
  the auth deadline it carries are unchanged. It returns the earliest time a session that owes
  TX, or an auth stamp still inside the window, is next due (0 = none) instead of a count; the
  closes are counted in `stats_t::peers_frozen` and `stats_t::auth_expired`. A link created
  through the node's transport vertex is reached by `transport_vertex_t::sweep`.
- **The socket links need `CONFIG_LWIP_NETIF_LOOPBACK=y`, and a full node holds 4 of lwIP's
  10 sockets, up from 2 (#2147).** On a chip the links now wait on one `poll(2)` wait module
  (`wait_poll.cpp`), whose doorbell is a loopback socket pair. The component refuses to
  configure when the poll adapter is built without `CONFIG_LWIP_NETIF_LOOPBACK`, so a project
  that turned it off must set it back on in its `sdkconfig`. The module and its doorbell take
  two more of `CONFIG_LWIP_MAX_SOCKETS` (default 10) on a full node: a project that sized
  that limit to its own sockets plus libtracer's old 2 must raise it by 2. The `full_node` and
  `concepts/one_link` examples set the option.
- **The ESP WebSocket links report through the core's link-state notifier (#2147).** The
  client link (`esp_ws_client_link_t`) and the `httpd` server link fire
  `transport_t::set_link_state_notifier`'s notifier with `up = false` on every path where they
  fired the link-down notifier. Code that installs its own notifier on one of these links
  calls `set_link_state_notifier` and takes a `bool up` parameter. The core changelog has the
  details.
- **The WS client's reconnect backoff runs on the application's clock (#2337).**
  `esp_ws_client_link_t` no longer waits out `CONFIG_LIBTRACER_WS_CLIENT_RECONNECT_BACKOFF_MS`
  on a timed condition wait; it reads no clock to space its re-dials. It now overrides
  `transport_t::sweep(now, deadline)`: while the link backs off, the first call stamps the end
  at `now` plus the backoff and answers it, and a call at or past that time starts the next
  dial. A link that is down for another reason answers one backoff after `now`, and an up link
  answers 0. The backoff is read in `now`'s units, so a node passes `now` in milliseconds.
  `transport_vertex_t::sweep` already calls it on every connection's link. A link whose
  application never calls `sweep` re-dials after a backoff on its next `send()` instead, and
  otherwise stays parked; a receive-only client link therefore needs `sweep` driven to recover
  from a refused or failed dial. The first `sweep` call hands the spacing to the clock for good,
  so sends no longer end a backoff. A connection that delivered a message and then died still
  re-dials at once, and teardown still ends a pending backoff at once.
- **The WebSocket client's `shut_down` waits for no thread (#2813).** On every thread it stores
  the stop, shuts the connection's socket down (the peer sees the close then), wakes the backoff
  and condemns a dial in flight, then returns; its one wait is a sender's non-blocking `send()`.
  `link_up()` reads false once it returns, except that a dial already resolved before the stop may
  report up until the receive task ends, one poll turn later; that task releases the connection as
  it ends. The destructor, at the graph's next `collect()`, joins the receive task, so the
  task's stack stays held until then.
- **A stalled peer holds at most one large block, and no refused publish closes a session
  (#2908).** `httpd_ws_link_t::kTxStallStrikes` and `stats_t::tx_stall_strikes` are removed.
  The link no longer counts other publishes' refused large-class draws against a peer whose
  last write moved no byte, which a producer loop could reach in microseconds and so close a
  live peer. Instead each session holds at most `httpd_ws_link_t::kTxLargePerPeer` (1) blocks of
  the large class: a further large frame for it is refused at its own queue and counted in
  `stats_t::enqueue_drops`, while every other peer still takes the block. Size the large class
  as the stalled peers to tolerate + 1 slots. A peer that stopped reading is closed by the
  application's liveness check (`sweep`) and counted in `stats_t::peers_frozen`; a socket error
  part-way through a frame still closes the session at once.

## [0.22.0] — 2026-11-02

### Changed

- **`httpd_ws_link_t`: an adopted teardown no longer waits for its session detach
  ([#2339](https://github.com/avatarsd-llc/libtracer/issues/2339)).** Destroyed from a task
  other than the server's, the link used to queue the detach and then poll for it for up to
  one second (`kDrainTurns` × `kDrainSliceMs`, both deleted), logging "session detach did not
  run on the httpd task" and leaking the session slots when it gave up. The destructor now
  queues the detach and returns. The work item owns the armed session slots and frees them
  once it has detached them, and the item itself is freed by whichever of it and the
  destructor finishes last. A wedged server task now costs the item and its slots until it
  runs, and a refused queue leaks them, logged. Destroyed from the server task itself, the
  detach still runs inline.
  Because those frees can now land after the destructor returns, `memory.state` must outlive
  the adopting server, as the header's lifetime rule already states; an app that freed it
  right after the link must now keep it until the server stops.
- **`esp_ws_client_link_t`'s teardown waits on its senders without a clock
  ([#2338](https://github.com/avatarsd-llc/libtracer/issues/2338)).** The destructor used to
  poll the in-flight sender count every millisecond with `sleep_for`. It now blocks on the
  count itself, and the last sender to leave wakes it. A sender that leaves while no
  teardown waits pays nothing more than before. Which senders teardown waits for is
  unchanged. No API change.
- **The chip links create their threads, queues and semaphores statically, from a block source
  ([#2288](https://github.com/avatarsd-llc/libtracer/issues/2288)).** No libtracer thread or
  queue on ESP-IDF comes from the platform heap any more: each thread is a
  `tr::static_thread_t`, a static FreeRTOS task whose `StaticTask_t` and stack are one block
  drawn from a source. The source rules:
  - New Kconfig `CONFIG_LIBTRACER_THREAD_STACKS` (default 4; 0 on the linux target and with
    `LIBTRACER_DEFAULT_ROOT_HEAP`) sizes a static thread-stack region of THREAD_STACKS x
    (`CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT` + 640) bytes, bound to
    `config_t::kThreadStackArenaBytes`. It is the default `link_memory_t::stack`
    (`tr::mem::stack_source()`), apart from the `CONFIG_LIBTRACER_ARENA_BYTES` arena, so a
    receive stack never comes out of the value and table pool. The default holds the full_node
    example's set (two udp receive loops and a link-liveness worker) plus one spare.
  - The tcp, udp and ws receive threads, the link-liveness worker and the TWAI dispatch task draw
    from it. A refused spawn is reported: a listener or udp link is not `ok()`, a dial link's
    creation answers `BACKPRESSURE`, a TWAI link's new `receiving()` stays false, and the
    region's `stats().refused` counts it. full_node's self-proof fails on a refusal there.
  - `twai_link_t` draws its ISR→dispatch queue storage and (as before) its TX pool from
    `twai_link_config_t::memory.io`, and its dispatch thread from `memory.stack`; both must
    outlive the link. The queue and the TX-slot semaphore are `xQueueCreateStatic` /
    `xSemaphoreCreateCountingStatic`. A refused queue leaves `ok()` false. `stack_size` still
    sizes the thread, now without `esp_pthread_set_cfg`.
  - `esp_ws_client_link_t`'s recv thread draws from `tr::mem::stack_source()`, never a source
    that dies with the link: a teardown mid-dial detaches it, and a detached task's block is
    released after the link is gone. A refused spawn makes `start_receiving()` answer false.
    `recv_stack` sizes it as before.
  - On the linux target `tr::static_thread_t` is a host pthread, as `std::thread` was: its
    FreeRTOS port runs tasks on one simulated CPU, where a receive loop blocked in a host socket
    call would starve the task that spawned it.
  - The private `esp_thread.hpp` helper (`esp::spawn_thread`) is gone.
- **BREAKING: the auth deadline is the application's
  ([#2257](https://github.com/avatarsd-llc/libtracer/issues/2257)).** `httpd_ws_link_t` no
  longer reads a clock or runs a timer for it. The per-link `esp_timer` sweep, the reap the
  link ran on every inbound frame and at every handshake, and
  `httpd_ws_config_t::auth_deadline_ms` / `httpd_ws_link_t::kDefaultAuthDeadlineMs` are gone.
  `close_frozen_peers(now, deadline)`, the liveness check the application already makes,
  now stamps each unauthenticated session and each silent upgraded socket with the first
  `now` that sees it. A later check whose `deadline` is past that stamp closes it with
  `kCloseAuthTimeout`, counted in `stats_t::auth_expired` and in the call's return value. An
  expired squatter holds its `max_peers` slot until the next check. Migration: drop
  `auth_deadline_ms` from the config and call `close_frozen_peers` on the application's own
  tick, with `deadline` set to `now` minus the auth window you want.
- **`esp_ws_client_link_t`: a read no longer holds a send, and a frame is masked once
  ([#2265](https://github.com/avatarsd-llc/libtracer/issues/2265)).** The recv thread used to
  read under the write mutex, so a send waited out a read and a read waited out a send. The read
  now takes no lock. The per-connection tx scratch is gone: each send draws its frame from
  `memory.io`, builds the whole frame there, gathering and masking the payload in one pass
  behind the header, and writes it as one `esp_transport_write` on the TCP parent: 2 lwIP calls
  per frame (a poll and a send) instead of 5, and no in-place mask and unmask inside IDF's
  `_ws_write`. A queued frame is stored already masked. PING and CLOSE now come up to the recv
  loop (`propagate_control_frames = true`), which answers them through the same write. A refused
  frame draw drops that frame and counts it on `tx_drops`; a store refusing the send side no
  longer keeps the connection down. A null `memory.io` now means the net sub-pool
  (`mem::net_source()`) for the frame and the queue slots, where the slots used to come from the
  heap. Each queue slot grows by the frame header (6 to 14 bytes), and the read scratch by 125
  bytes, so a PING or CLOSE, whose payload IDF reads whole, always fits, even in the middle of a
  fragmented message. `timing().write_timeout_ms` is now a half of the write budget, not a
  third, since a frame's write spends it on two legs (625 ms at the 5 s watchdog fallback, was
  416 ms). With `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS`, `tx_frames` and `tx_bytes` now include
  the PONG and CLOSE replies.

### Fixed

- **`httpd_ws_link_t` grows its reassembly buffer geometrically and charges each fragment to
  the reassembly cap.** The buffer doubles from 8 bytes up to the 32 KiB cap and never draws
  a block past it, so a message cut into many small fragments costs O(log n) regrows rather
  than a block sized past the cap. Each fragment is now charged its payload plus a 2-byte
  frame header against the cap, so a run of empty fragments is dropped like an oversized
  message, counted in the session's `rx_drops`. A fragmented message now carries a little
  less than 32 KiB of payload: 2 bytes per fragment go to the charge.

- **`httpd_ws_link_t::slot_link` is removed (#2234).** The router now records which session
  holds each slot and egresses through `peer_link_of`, so a late departure no longer retires
  the anchor of a successor still pending authentication (see core's changelog).

### Changed (breaking)

- **`esp_ws_client_link_t` sends through the shared egress module; the
  `CONFIG_LIBTRACER_WS_CLIENT_TX_QUEUE_DEPTH` Kconfig is removed
  ([#2277](https://github.com/avatarsd-llc/libtracer/issues/2277)).** A sender that finds a
  write in flight still returns at once, but its frame now waits in its vertex's lane ring
  (shaped by the vertex's retention depth, as on every POSIX stream link) or, for a frame from
  no vertex, in the control lane (8 frames, best-effort: the oldest is shed and counted in
  `tx_drops`). **Waiting frames are bounded by `tx_bytes`.** The client masks each frame, so a
  waiting frame is its own block from `memory.io`, not a shared reference. Each one is charged
  to the link's `tx_bytes` budget while it waits. A frame that would take the waiting total
  past `tx_bytes` is dropped and counted in `tx_drops`, so a stalled peer pins at most
  `tx_bytes` of waiting frames. The new `tx_held_bytes()` reports the current total. Beyond that
  budget there is only the frame being written, as before, and one small ring block per lane
  that holds a frame (16 B + 4 B per entry on rv32). Before, the link kept 2 slots by default,
  each growing to up to `tx_bytes` and held for the link's life. Now nothing is held while no
  write is in flight. One edge case: a frame whose block (the payload plus its masked header
  and bookkeeping) is larger than `tx_bytes` can be written directly but cannot wait, so it is
  dropped if it meets a write in flight. The retained send
  (`send(head, value, lane)`) now carries its lane instead of lowering to the control lane.
  **Migration:** drop `CONFIG_LIBTRACER_WS_CLIENT_TX_QUEUE_DEPTH` from `sdkconfig` /
  `sdkconfig.defaults`. `tx_bytes` now also bounds what may wait behind a stalled write.
- **`esp_ws_client_config_t::defer_recv` is removed; every `esp_ws_client_link_t` defers its
  first dial ([#2249](https://github.com/avatarsd-llc/libtracer/issues/2249)).** The default
  (`false`) spawned the recv thread in the constructor, which dialled at once, so a peer's
  push-on-connect could be decoded into an empty sink and dropped with no counter moving.
  **Migration:** drop `.defer_recv = ...` from the config. The owner installs its receivers and
  then calls `start_receiving()`, which spawns the recv thread; the creating write to the
  module's `conn` endpoint already does this. A link that is never armed never dials and holds
  no recv thread.

## [0.21.0] — 2026-10-22

### Fixed

- **A reused session slot gets a fresh name.** `httpd_ws_link_t` named a session `p<slot>`,
  so a session in a reused slot answered to its predecessor's name and a route another node
  held for the predecessor kept reaching it. The name is now `p<slot>~<gen>`, the slot's
  handle spelled out (`kSlotNameChars` grows from 22 to 24). A delivery along a stale route is
  refused and the far node's edge is reaped. `slot_link(slot)` is the new session-anchor
  egress (see core's changelog).

## [0.20.0] — 2026-10-20

### Added

- **The `LIBTRACER_DEFAULT_SHARE_HINT` Kconfig choice
  ([#2226](https://github.com/avatarsd-llc/libtracer/issues/2226)).** It binds core's
  `config_t::kDefaultShareHint` in the generated `config_override.hpp`: the copy-or-share hint
  a vertex that declares none answers. The default follows the block source, as before; `Copy`
  restores the copy-by-default posture the component had before #2143, with `SHARE` declared
  on the vertices that should keep their receive blocks.
- **`httpd_ws_link_t::close_frozen_peers(now, deadline)`, the application's liveness check
  ([#2198](https://github.com/avatarsd-llc/libtracer/issues/2198)).** A session owes TX while a
  frame waits for its socket; one that owed it and moved no byte since the application's
  deadline is condemned on the httpd task, through the flush the call posts. The link reads no
  clock. Each close is counted in the new `stats_t::peers_frozen`, appended after
  `rx_drain_waits` (the struct grows from 15 to 16 tallies), and in `sessions_condemned`.

### Changed

- **`httpd_ws_link_t` rings the httpd task once per burst, not once per peer
  ([#2146](https://github.com/avatarsd-llc/libtracer/issues/2146)).** A broadcast stores the
  shared frame in every peer's waiting slot first and then wakes a parked drain and posts the
  flush once, so one flush writes them all. Before, each peer's store rang on its own, and an
  httpd task of higher priority than the producer ran a flush for every peer: a broadcast to
  8 peers cost 8 posted flushes, about 24 task switches, where it now costs 1 flush and about
  3 [est, a static count from code; silicon measurement pending]. A refused flush still takes
  back, and counts, every frame it would have written.
- **A unicore chip build binds `kSingleCore`, so its frame bracket pays no fence
  ([#2126](https://github.com/avatarsd-llc/libtracer/issues/2126)).** The generated config
  fragment derives it from `CONFIG_FREERTOS_UNICORE` on a chip target; the `linux` target and
  the early expansion pass keep `false`. `critical_pool.cpp` static-asserts the value against
  `sdkconfig.h`. On the ESP32-C6 the outermost bracket goes from 3 fences to 0 and
  `.flash.text` shrinks by 32 B; a dual-core chip such as the ESP32 or ESP32-S3 is unchanged.
- **The recommended sdkconfig turns lwIP core locking on
  ([#2131](https://github.com/avatarsd-llc/libtracer/issues/2131)).** The README's new
  *Recommended sdkconfig* section sets `CONFIG_LWIP_TCPIP_CORE_LOCKING=y` and
  `CONFIG_LWIP_TCPIP_CORE_LOCKING_INPUT=y`, and the `full_node` and `concepts/one_link`
  examples carry both. A socket call then takes the lwIP core mutex in the calling task instead
  of a round trip to the tcpip task: about 8 fewer task switches per inbound WebSocket frame
  and about 6 fewer per queued send per peer [est, from code; silicon measurement pending].
  The component's own code is unchanged; an app that keeps the IDF default keeps today's
  behaviour.
- **`esp_ws_client_link_t` holds nothing connection-sized while it is not connected
  ([#1606](https://github.com/avatarsd-llc/libtracer/issues/1606)).** The read scratch
  (`rx_bytes`, from `memory.state`) and the write scratch (`tx_bytes`, from `memory.io`) are
  drawn when a handshake lands and returned, with the transport pair, when that connection
  goes down. A store that refuses one is now backpressure: the fresh connection is closed and
  the attempt counts as a failed dial, where it used to abort the constructor (read scratch)
  or leave a zero-size write scratch (`tx_bytes()` reported 0). `rx_bytes()` and `tx_bytes()`
  now always report the configured ceilings. A `defer_recv` link spawns its recv thread in
  `start_receiving()` instead of parking one from the constructor. The link now overrides
  `transport_t::shut_down()`: it stops the recv thread and closes the connection at once, and
  the destructor returns the memory.

### Fixed

- **An adopted `httpd_ws_link_t` returns its handler gate at teardown when no WebSocket client
  is left ([#2202](https://github.com/avatarsd-llc/libtracer/issues/2202)).** The destructor hands
  the gate to its session-detach work item, which asks the server, on its own task after the
  URI unregister, whether any WebSocket client is open. With none, nothing can reach the gate
  and the item returns it to `memory.state`. With any (a session still closing, a peer that
  never sent a frame, a client of another route), or when the check cannot run on the
  server's task, the gate is kept as before. With no peer connected the teardown only queues that item and returns at
  once, as before; it never waits for it.
- **The QSBR registry is 80 B of `.bss` instead of 528 B
  ([#2111](https://github.com/avatarsd-llc/libtracer/issues/2111)).** The component's 8 edge-pin
  slots now size the QSBR participant table too, where it used to inherit core's 32, and the
  retired table is linked only under `reclaim_qsbr_t`. On an ESP32-C6 `full_node` image,
  `.dram0.bss` shrinks by 448 B. `critical_pool.cpp` static-asserts that the participant count
  follows `kEdgePinSlots`.

- **`httpd_ws_link_t` no longer lets one frame replace another
  ([#2195](https://github.com/avatarsd-llc/libtracer/issues/2195)).** Since #2095 a newer frame
  replaced whatever frame was waiting for the peer, and even a wire frame not one byte of which
  had gone out. A session subscribed to two vertices lost one of them, and one-shot frames
  (events, ANNOUNCE, replies) were overwritten by whatever came next.
  - Each session now holds its wire frame and up to `kTxWaitDepth` (8) frames waiting behind
    it, in order, across every lane.
  - Only a newer SAMPLE of the same path replaces a waiting frame, or a wire frame not one
    byte of which has gone out, and it is counted as `tx_conflated`, per peer and link-wide.
    Frames of other paths, STREAM frames and frames from no vertex wait in order.
  - Each lane is also bounded by its depth, and frames from no vertex by
    `kEgressControlDepth` (8). A best-effort STREAM at its depth, or at the per-peer cap,
    sheds its own oldest frame, counted as `tx_conflated`. A full reliable STREAM or control
    lane refuses the new frame.
  - A frame offered to a full reliable or control lane, or to a full queue with nothing of its
    lane waiting, is refused and counted
    in `stats_t::enqueue_drops`. That refusal is counted, not logged per frame. A refused node
    draw also counts there, and logs. `stats_t`'s layout is unchanged and pinned by
    `static_assert`.
  - A full-queue refusal is never a stall strike, so a healthy peer subscribed to many
    vertices is not disconnected by a burst. `tx_stall_strikes` now comes only from a peer
    that pins the large class while its socket takes nothing. A peer that receives only
    small frames and never drains holds its seat and at most 9 frames until the transport
    fails it.
  - The 8 is per peer, across every vertex: a burst to more than 8 vertices on a busy socket
    loses its tail, counted. The refusal is counted link-wide only; a per-session count would
    change the pinned `stats_t` layout and is a follow-up.
  - The first waiting frame uses a node inside the session slot. Each further one draws a
    20 B node (on 32-bit targets) from `memory.io` while it waits. Each frame reference keeps
    its lane's policy in the key's two low bits, so it grows by the key alone:
    `peer_tx_bytes()` is 49 B per session on the ESP32-C6, up from 41 B.
  - A slow peer gets its held frames oldest first across paths, and the newest value of each
    SAMPLE path.

### Breaking

- **The static arena shares a stored value by default; the copy-always binding is gone
  ([#2143](https://github.com/avatarsd-llc/libtracer/issues/2143), RFC-0022 Amendment 3).** The
  generated `config_override.hpp` no longer binds `kShareThresholdBytes = SIZE_MAX`: core deleted
  the knob, and copy-or-share is now a trait of the block source the build composes. This
  component's static arena always shares, because frame ingress draws each receive block at the
  frame's exact length, so a trailer-less write received on an owning RX source keeps its block
  instead of copying into a second one from the same arena. The ingress-loan reserve is taken
  only where it is free in the arena's size class.
  **Migration:** a vertex whose value is long-lived and should not hold its receive block
  declares `vertex_policy_t{.share_hint = tr::graph::share_hint_t::COPY}`; an override that set
  `share_threshold_bytes` replaces it with a hint. To keep the old copy-always posture
  build-wide, choose `Copy` under `LIBTRACER_DEFAULT_SHARE_HINT`
  ([#2226](https://github.com/avatarsd-llc/libtracer/issues/2226)).

- **`httpd_ws_link_t`: the subject an in-band ACCEPT binds is the session's caller context,
  and the credential hook is told which session it is judging
  ([#1846](https://github.com/avatarsd-llc/libtracer/issues/1846)).**
  - `auth_fn_t` widens to `auth_result_t (*)(void* ctx, int sockfd, std::span<const std::byte>
    payload)`. `sockfd` is the session's socket descriptor, the same key an admission
    predicate reads with `httpd_req_to_sockfd(req)` at the handshake, so an embedder that
    admitted a socket provisionally can act on that session when its credential is accepted.
    **Migration:** add the `int` parameter to your hook; ignore it if you do not need it.
  - `auth_result_t::subject` is now what the graph sees. The link overrides
    `transport_t::peer_subject`, so every later frame of the session is gated by `:acl` and
    reaches a handler's `write_ctx_t::subject` under that subject instead of the link name
    `p<slot>`. It also overrides `inbound_peer`, so the same holds at `peer_named = false`. The
    subject is answered only for the slot generation that bound it, and it is cleared at the
    claim and at the close, so it never survives slot reuse. A session that binds no subject
    (no hook, an empty subject, or `ADMIT_AUTHENTICATED`) keeps the link-name caller, byte for
    byte. **Migration:** an `:acl` that granted a WebSocket session by its `p<slot>` name must
    name the subject your hook binds instead.
  - A subject is stored whole or not at all. An ACCEPT whose subject is longer than
    `kMaxSubjectChars` or contains a NUL byte binds nothing: it is answered as a REJECT
    (closed with `kCloseAuthFailed`, counted in `stats_t::auth_rejected`). It used to be
    truncated to `kMaxSubjectChars`.
  - Cost: one byte of per-session state (the subject length; the subject was already stored), one
    indexed load and a generation compare per locally terminating operation, and on a flat
    link one 8-byte store per delivered frame.

- **BREAKING: `httpd_ws_link_t` holds one latest-wins TX slot per peer, and a slow peer no
  longer blocks the others ([#2095](https://github.com/avatarsd-llc/libtracer/issues/2095)).**
  Each send gathers its frame once into one refcounted block drawn from `memory.io`, and every
  destination peer's slot takes a reference to it: one frame on the wire and one waiting per
  peer, no per-peer copy. A newer frame for that peer replaces the waiting one, and the
  replacement is counted. The link posts one flush to the httpd control queue, whatever the
  number of frames or peers behind it, and the flush writes each socket without waiting: a full
  socket keeps its frame, part-written if need be. The httpd task is therefore never held by
  one peer's send window. A held frame is moved by the link's own events, with no timer: the
  flush re-posts itself while a held write still moves bytes, and the next post, an inbound
  frame on any session, or `flush_held()` resumes it. A peer whose socket takes zero bytes
  across `kTxStallStrikes` (64) consecutive replacements is struck and disconnected through
  the existing strike path, and a large frame refused because a peer like that pins the large
  class counts against that peer the same way; a hard socket error is still a strike, and a partial frame cut
  off by one still condemns the session (#951). In-call replies keep the bounded blocking
  write. The TX wait that slept on the clock when the pool was full is gone, along with the
  pool. A leaving peer drops its references, and the last reference frees the block.
  - Removed: `httpd_ws_config_t::tx_pool_slots`, `httpd_ws_link_t::kDefaultTxPoolSlots`,
    `tx_slot_capacity()`, `tx_slots_busy()`, `tx_reply_reserve()`, and
    `stats_t::tx_pool_misses` / `tx_pool_waits`. Drop the knob from configs; there is no
    link-wide depth left to size.
  - Added: `stats_t::tx_conflated` (link total), `link_counters_t::tx_conflated` (per peer,
    through `enumerate_peer_stats`), `stats_t::tx_stall_strikes`, `kTxStallStrikes`,
    `flush_held()` (the app's resume seam for a held frame), and `peer_tx_bytes()`, the
    per-session TX cost. `drop_stats().dropped_tx` now includes the replaced frames.
  - RAM at the defaults (x86-64): `buffer_bytes()` is 3,648 B per link (was 10,648 B with
    the pool), plus `peer_tx_bytes()` = 37 B per admitted session (two frame references and
    the stall count), so 3,685 B at one session, 3,796 B at four and 3,944 B at eight. A
    frame in flight costs one block (a 64 B header plus the frame) however many peers it
    goes to, held until its last peer has written it. `max_peers` stays 0 by default, meaning
    unbounded.

## [0.19.1] — 2026-10-11

### Changed

- **`httpd_ws_link_t`, `esp_ws_client_link_t` and `twai_link_t` are `final`, and their
  destructors are no longer virtual
  ([#2022](https://github.com/avatarsd-llc/libtracer/issues/2022)).** The core seam bases
  (`transport_t`, `can_link_t`) now have protected, non-virtual destructors, so the component
  archive no longer names `operator delete` from a deleting destructor in every object that
  emits a link's or a source's vtable. Own a link as its concrete type or through
  `tr::mem::make_poly`, as the component already does; see the core CHANGELOG for the
  migration.
### Added

- **`CONFIG_LIBTRACER_DEFAULT_ROOT_HEAP`: no static arena, the system heap as the default
  root ([#2090](https://github.com/avatarsd-llc/libtracer/issues/2090)).** Off by default.
  On, it binds `kArenaBytes = 0`: no arena region, heads table or root object is linked, which
  gives back about 5.2 KB of static RAM at a 4 KiB arena on esp32c6, and every default the
  application has not redirected draws from the heap instead. `CONFIG_LIBTRACER_ARENA_BYTES`
  is hidden while it is on. With it off nothing changes, except that the arena's free-list
  heads now scale with `CONFIG_LIBTRACER_ARENA_BYTES`; the 32 KiB and 256 KiB defaults
  otherwise behave as before (see the core CHANGELOG).
- **`CONFIG_LIBTRACER_NOISE_CRYPTO_PSA`: the Noise link's crypto over ESP-IDF's mbedTLS
  ([#2072](https://github.com/avatarsd-llc/libtracer/issues/2072)).** On, the component
  defines `LIBTRACER_NOISE_CRYPTO_PSA` for every includer, so `security_noise.hpp`'s
  `default_crypto_t` is the PSA backend, passes mbedtls on as a public requirement, and selects
  `CONFIG_MBEDTLS_CHACHA20_C` and `CONFIG_MBEDTLS_CHACHAPOLY_C`, which ESP-IDF leaves off.
  The app also gives mbedTLS static key slots, sized for its own PSA users, through an
  `MBEDTLS_USER_CONFIG_FILE`; ESP-IDF has no option for it. The Kconfig help gives the sizing
  rule (at least 6 slots per Noise link, 32 B buffers for Noise) and the header. A Noise-only
  image needs 8 slots of 32 B, 360 B of `.bss` on an ESP32-C6, against 76,616 B for mbedTLS's
  unsized default. A NARROW image that needs PSA for nothing else is better served by
  libsodium. Default `n`: the module is header-only, so
  an image that leaves it off builds as before.

## [0.19.0] — 2026-10-09

### Added

- **`CONFIG_LIBTRACER_CREATION_HOOKS` — a Kconfig switch for `config_t::kCreationHooks`
  ([#2000](https://github.com/avatarsd-llc/libtracer/issues/2000)).** On, the component's
  generated override fragment binds `kCreationHooks = true`, so a parent vertex can carry a
  creation hook (RFC-0030 §7.2). Default `n` (RFC-0030 §18 Q5): an image that leaves it off
  builds as before, and `graph_t::set_creation_hook` answers `SCHEMA_NOT_FOUND`.

- **`twai_link_config_t::memory` — the CAN link takes `link_memory_t`
  ([#1880](https://github.com/avatarsd-llc/libtracer/issues/1880)).** The shape the two
  WebSocket links take. Only `io` is read: the in-flight TX pool (`tx_queue_depth + 1` slots
  and their flags) is drawn from it once, at construction. The default is the net sub-pool,
  which is the process heap on a chip build, so existing code compiles unchanged and behaves
  as before. The member is last in the aggregate.

### Breaking

- **The default root is a static arena, not the heap
  ([#1783](https://github.com/avatarsd-llc/libtracer/issues/1783), ADR-0083).** The component's
  `kSlabPool = false` now selects core's MCU default root: one `.bss` array of the new
  `CONFIG_LIBTRACER_ARENA_BYTES` (default 32,768; 262,144 on the `linux` target), from which
  everything a graph built without a source draws: values, registration tables, and the
  router and link defaults, so the link `memory` defaults (`twai_link_config_t::memory` and
  the WebSocket links') are the arena's net sub-pool, not the process heap. Measured on
  `full_node` for esp32c6: libtracer static RAM 469 B → 34,405 B (the arena, its free-list
  heads and the root), flash code 183,566 B → 183,464 B.
  The RAM was heap before, taken at run time.
  - **Migration.** Size `CONFIG_LIBTRACER_ARENA_BYTES` against the `:stats.mem.values`,
    `.tables` and `.net` peaks, or inject your own block source. A UDP link on the default
    sources needs 64 KiB for its receive scratch and 64 KiB per receive segment unless its SPEC
    sets `max_frame`. To keep the heap, construct the graph with `tr::mem::heap_source()`.
- **The ESP-IDF links allocate through the one allocation seam
  ([#1880](https://github.com/avatarsd-llc/libtracer/issues/1880), ADR-0083).**
  `httpd_ws_link_t`, `esp_ws_client_link_t` and `twai_link_t` no longer hold a `std::vector`,
  `std::string`, `std::unique_ptr`, `std::shared_ptr`, `std::function` or a bare `new`. This
  is the migration #1780 made for the core transports. Connection state is drawn from
  `memory.state`: the handler gate, the registered URI, the session table and each session
  with its reassembly buffer, the resolution handles, the RX scratch, an RX frame too large
  for it, the control-queue work items, and the client's dial slot and read scratch. Egress
  is drawn from `memory.io`: the server's TX slot pool, its inline payload block, the large
  class and a payload past both. A peer's routable name (`p<slot>`) and the refusal close
  reason are held in place, so they cost no allocation. On a chip build both stores default
  to the process heap, so the per-link RAM is unchanged; the ESP-IDF footprint delta is in the
  pull request.
  - **A refusal at construction aborts.** The gate, the URI, the RX scratch, the TX pool, a
    valid large class and the client's dial slot and read scratch are drawn by the
    constructor. A store that refuses them is a sizing bug, so the constructor aborts naming it
    (`mem::exhausted_at_init`). Before, the server link degraded: a missing RX scratch moved
    every frame to the per-frame path, a missing TX pool dropped every send, a missing large
    class fell back to the per-frame payload, and a missing gate left `ok()` false.
    **Migration:** size `memory.state` and `memory.io` to hold what the knobs ask for
    (`httpd_ws_link_t::buffer_bytes()` reports what the server draws for its buffers).
  - **A refusal at run time sheds one peer or one frame, counted.** A new session the store
    cannot hold is refused like a peer past `max_peers` and counted on
    `stats_t::peers_refused`. A reassembly buffer is a dropped message on the session's
    `rx_drops`, a receive buffer past the scratch is `stats_t::rx_dropped_alloc`, a TX payload
    is an enqueue drop, and a resolution handle is a `peer_link` that answers null.
  - **Store lifetime.** Both stores must outlive the server's last callback into the link: the
    destructor in owning mode, the adopting server in adopted mode. A queued work item or a
    send that drains after the link is gone returns its block then. The client's
    `memory.state` must outlive its recv thread, because a dial the destructor condemned
    returns the dial slot when it resolves, up to `kDialTimeoutMs` later. The defaults are
    process-wide and never destroyed. **Migration:** an application that injects its own
    stores keeps them alive for that long.
  - `httpd_ws_config_t::memory.io` was unused and is now the server's egress store.
    **Migration:** none for the default. An application that set it to a small or refusing
    store sizes it for the TX pool.
  - `esp_ws_client_config_t::ws_path` and `::handshake_headers` are `std::string_view`, and the
    constructor takes `std::string_view host`. The link copies all three into its dial slot.
    **Migration:** pass views that live through the constructor call. Do not assign a
    temporary `std::string` to either field: the view dangles before the constructor reads it.
  - `httpd_ws_link_t::peer_stats_visitor_t` is `tr::function_ref_t<void(const peer_stats_t&)>`.
    A lambda over any number of locals no longer allocates. **Migration:** pass a callable
    that lives through the `enumerate_peer_stats` call, as every caller already does. A
    visitor can no longer be stored in that type.
  - The links are built with `mem::make_poly`, like the core transports. That lets one be
    owned through `transport_ptr_t`, or handed to `can_transport_t`, without
    `std::make_unique`. The host suites build every link this way.

## [0.18.1] — 2026-10-07

No component-specific changes. The component vendors the C++ core, so it carries core's 0.18.1 fixes. Released in lockstep with core.

## [0.18.0] — 2026-10-05

### Added

- **`admission_verdict_t::REFUSE_AFTER_UPGRADE` — a refusal the peer can read
  ([#1857](https://github.com/avatarsd-llc/libtracer/issues/1857)).** A browser's `WebSocket`
  API hides the HTTP status of a refused upgrade, so a peer turned away by `REFUSE` sees close
  1006, the same as a network loss. The new verdict lets the upgrade complete, then sends a
  close frame with `httpd_ws_config_t::refusal_close_code` (0, the default, means
  `httpd_ws_link_t::kCloseTryAgainLater`, 1013) and the optional
  `httpd_ws_config_t::refusal_close_reason`, cut to `kMaxCloseReasonBytes` (123). The refused
  socket takes no peer slot, no pending-handshake row and no deadline, and the link handles
  none of its frames. It is counted in `stats_t::peers_refused`. The close is queued onto the
  httpd task at the handshake, one small work item per refusal; if that queue refuses the
  item, the verdict falls back to `REFUSE`. `REFUSE` is unchanged. The new enumerator and the
  two new config members come last, so existing code compiles unchanged.
- **`esp_ws_client_config_t::memory` — the WebSocket client link takes `link_memory_t`
  ([#1661](https://github.com/avatarsd-llc/libtracer/issues/1661)).** The shape is the server
  link's (`httpd_ws_config_t::memory`). `rx` opts in to owning delivery: each complete message
  is copied once out of the read scratch into a block from that source, through `alloc_rx`, so
  a message at the share threshold carries the RFC-0028 §6.9 ingress-loan reserve. It is then
  delivered as a rope (`delivers_ropes()` is true), and a refusing source is a drop counted on
  `dropped_rx()`. `nullptr`, the default, keeps borrowed delivery with no per-message
  allocation. `io` backs the masked-frame scratch (`tx_bytes`), the queue slots and the base
  gather temporary; null means the process heap, and a store that refuses the scratch leaves
  `tx_bytes()` at 0. New accessor `rx_backend()`. Not covered, because IDF exposes no allocator
  hook: the read scratch (`rx_bytes`), the transport pair each dial builds, the
  `CONFIG_WS_BUFFER_SIZE` handshake buffer (set `CONFIG_WS_DYNAMIC_BUFFER` to free it after
  each handshake), and the transport's own buffer for each PING or CLOSE payload. Existing code
  compiles unchanged and behaves as before; the member is last in the aggregate.

### Changed

- **A chip target's publishes reserve two inline subscriber slots, not eight
  ([#1708](https://github.com/avatarsd-llc/libtracer/issues/1708)).** The generated config
  fragment sets `kInlineFanout = 2` on every chip target (the `linux` host target keeps core's
  8). Each publish reserves its subscriber snapshot on the publishing task's stack, so this
  returns six views on every publishing frame: `graph_t::fan_out` measures 304 B at 8 and
  128 B at 2 (rv32 `-Os`, GCC 15.2, `-fstack-usage`). A vertex with more than two subscribers
  still delivers to all of them, through the overflow vector.
- **`twai_link_t::on_receive` takes the heap-free `rx_fn_t`
  ([#1671](https://github.com/avatarsd-llc/libtracer/issues/1671)).** Core's
  `can_link_t::rx_fn_t` is now a `tr::inline_fn_t` with two pointers of inline storage, so the
  dispatch task's per-frame callback snapshot is a three-word copy and never allocates.
  **Migration:** an application that registers its own receive callback on a `twai_link_t`
  captures at most two pointers (or one pointer to a struct); a larger or owning capture fails
  to compile.
- **The generated config fragment no longer sets `kSingleWriter`
  ([#1718](https://github.com/avatarsd-llc/libtracer/issues/1718)).** Core removed the trait,
  which no code read, and now refuses a fragment that still sets it. The chip targets keep
  `guard_t = tr::esp::critical_guard_t` and `lkv_slot_t = single_writer_slot_t`, so nothing
  changes at run time. **Migration:** an application that replaces the fragment with its own
  deletes its `kSingleWriter` line.
- **Chips without atomic read-modify-write count segment references under the component's
  critical section (inherited from core,
  [#1722](https://github.com/avatarsd-llc/libtracer/issues/1722)).** Core's segment refcount
  now follows the target. Where the 32-bit atomic is not always lock-free (the ESP32-C3's
  rv32imc core, for one), a clone or drop is a load and a store inside one
  `tr::esp::critical_guard_t` section instead of a libatomic call. That is the same treatment
  #1715 gave the write sequence. Chips whose atomic is lock-free (the C6, for one) are
  unchanged. Nothing to migrate for an application that
  uses the generated fragment; core now refuses the `LIBTRACER_NO_ATOMIC` macro.
- **`httpd_ws_link_t` paces a peer that never stops sending
  ([ADR-0085](../../../../docs/adr/0085-ingress-drain-budget-waits-for-the-idle-task-not-a-clock.md)).**
  The link reads at most `CONFIG_LIBTRACER_WS_SERVER_RX_DRAIN_FRAMES` frames (default 32) or
  `CONFIG_LIBTRACER_WS_SERVER_RX_DRAIN_BYTES` payload bytes (default 32,768) back to back while
  its core never goes idle. Both default to `0` (no pacing) in a build whose task watchdog does
  not watch the idle task of every core, because a non-zero budget needs a core that idles. Then it stops reading until that core's idle task has run once. The
  unread bytes stay in the socket and TCP flow control holds the peer, so nothing is dropped. The
  link adds no timer and reads no clock: it installs one FreeRTOS idle hook per core, once per
  process. A link whose peers leave the core idle now and then never waits. New
  `stats_t::rx_drain_waits` counts the waits. A send queued from another task while the drain is
  parked is sent from inside the park, on the httpd task, and the park goes on: a push from a
  producer task is never held behind it, and a peer that provokes a send per frame buys no
  ingress with it. A drain also ends when its in-call replies reach a quarter of lwIP's send
  buffer, and a session whose drain shows the flood shape (half the lwIP segment queue in
  frames, back to back) is switched from `TCP_NODELAY` to Nagle until its next light drain, so its burst of
  replies cannot fill the segment queue while the unread ingress holds the peer's ACKs back; an
  interactive session never reaches that shape and keeps the no-delay path. New
  `stats_t::tx_send_failed` (also summed into `drop_stats().dropped_tx`)
  counts frames the socket write itself refused, which until now left only a WARN line.
  **Observable:** under a sustained inbound flood the
  httpd task, and every session on it, now pauses each budget until the core idles, which
  includes waiting for lower-priority ready tasks on that core to block. **Migration:**
  none; set either option to `0` to remove that budget.
- **The generated config fragment binds `guard_t`, not `reader_guard_t`
  ([#1703](https://github.com/avatarsd-llc/libtracer/issues/1703)).** Core renamed the config
  member and now refuses a fragment that still defines the old name. On every chip target the
  component's fragment binds `using guard_t = tr::esp::critical_guard_t;`, so the interrupt-masked
  guard stays the one the LKV slot, the pools and the write-sequence bump open. Nothing changes
  for an application that uses the generated fragment. **Migration:** an application that
  replaces the fragment with its own renames `reader_guard_t` to `guard_t` there.
- **The generated config fragment binds `kHeapSmallBlockBytes = SIZE_MAX`
  ([#1768](https://github.com/avatarsd-llc/libtracer/issues/1768)).** Core's heap backend now
  splits a segment larger than this threshold into two blocks, to keep a 1 KiB value on glibc's
  tcache fast path. `multi_heap` has no such fast path, so the component keeps one block per
  heap segment, the layout v0.17.0 shipped. Nothing changes on a chip.
- **The generated config fragment binds `kSizeClasses[] = {SIZE_MAX}` in place of
  `kHeapSmallBlockBytes = SIZE_MAX`
  ([#1775](https://github.com/avatarsd-llc/libtracer/issues/1775)).** Core replaced the split
  threshold with a size-class table that its placement module reads; the table's last row is the
  split point. One row of `SIZE_MAX` keeps one block per heap segment, as before. Nothing changes
  on a chip. **Migration:** an application that replaces the fragment with its own renames
  `kHeapSmallBlockBytes = N` to `kSizeClasses[] = {N}` there.

- **The generated config fragment binds `kSlabPool = false` in place of `kSizeClasses[] =
  {SIZE_MAX}` ([#1777](https://github.com/avatarsd-llc/libtracer/issues/1777)).** Core's host
  default is now a size-classed slab pool, and the heap backend no longer splits a segment, so
  the table no longer chooses a split point. `multi_heap` is the chip's allocator: the component
  keeps the heap backend on it, one heap block per segment, as before, and its threads carry no
  slab-pool cache. Nothing changes on a chip. **Migration:** an application that replaces the
  fragment with its own drops its `kSizeClasses` line and binds `kSlabPool = false` there.

## [0.17.0] — 2026-10-01

### Changed

- **BREAKING — the two link modules are opt-in
  ([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670)).** New
  `CONFIG_LIBTRACER_BUS_LINKS` (default `n`) binds `kBusLinks`, and
  `CONFIG_LIBTRACER_SELF_HEAL_LINKS` now defaults to `n`. `CONFIG_LIBTRACER_TRANSPORT_CAN`
  `depends on` the bus symbol, so a stock image carries no CAN/TWAI plane. The WebSocket
  SERVER link is split out of `CONFIG_LIBTRACER_TRANSPORT_WS` into its own
  `CONFIG_LIBTRACER_WS_SERVER` (default `n`), which SELECTS `CONFIG_LIBTRACER_BUS_LINKS` and
  `CONFIG_HTTPD_WS_SUPPORT`: `httpd_ws_link_t` is a bus by construction, so an image that serves
  WebSocket can never be built without the bus tier, and `httpd_ws_link.cpp` `static_assert`s
  `kBusLinks` for any build that got around the select. `httpd_ws_link_t::ok()` no longer has a
  bus-less arm. `CONFIG_LIBTRACER_TRANSPORT_WS` alone now builds only the client link.
  **Observable:** a stock image has no `httpd_ws_link_t` (naming it is a link error), and
  config-created udp/tcp/ws DIALs dial eagerly. **Migration:** a node that serves WebSocket
  sets `CONFIG_LIBTRACER_WS_SERVER=y`; a node that uses CAN sets `CONFIG_LIBTRACER_BUS_LINKS=y`;
  a node that wants self-healing DIALs sets `CONFIG_LIBTRACER_SELF_HEAL_LINKS=y`. The
  `full_node` example sets all three in its `sdkconfig.defaults`.
- **BREAKING — link construction takes one config aggregate (RFC-0028 slice 10,
  [#1593](https://github.com/avatarsd-llc/libtracer/issues/1593)).** Both link constructors
  change, and there are no shims:
  - `httpd_ws_link_t(bind_port, const httpd_ws_config_t& = {})` and `httpd_ws_link_t(server,
    uri, const httpd_ws_config_t& = {})` take `httpd_ws_config_t{max_peers, peer_named,
    send_timeout_ms, auth_deadline_ms, rx_scratch_bytes, tx_pool_slots, tx_inline_bytes,
    tx_large{bytes, slots}, memory{rx, io}}`.
  - `esp_ws_client_link_t(host, port, const esp_ws_client_config_t& = {})` takes
    `esp_ws_client_config_t{ws_path, handshake_headers, rx_bytes, tx_bytes, recv_stack,
    defer_recv}`.

  **Migration:** each positional argument moves to the member of the same name.
- **BREAKING (inherited from core) — `tr::esp::portmux_sync_t` is removed.** Core unified the
  pool's sync policy with the LKV slot's `reader_guard`. `tr::esp::critical_pool_t` is now
  `synchronized_pool_t<critical_guard_t>`, over the same interrupt-masked guard the chip's LKV
  slot uses. **Migration:** a direct `synchronized_pool_t<portmux_sync_t>` becomes
  `tr::esp::critical_pool_t`.
- **A failed WebSocket client dial releases its handles at once
  ([#1606](https://github.com/avatarsd-llc/libtracer/issues/1606) ask 2).** A failed dial
  now destroys its client and transport handles before the backoff sleep, instead of holding
  them until the next attempt.
- **BREAKING — dial counting and the failed-dial warning are opt-in, per image
  ([#1662](https://github.com/avatarsd-llc/libtracer/issues/1662); #1606 ask 1).** New Kconfig
  option `CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS`, default `n`. With it on,
  `esp_ws_client_link_t::stats_t` has `dial_attempts` and `dial_failures`, and each failed
  dial logs a WARN, limited to one a minute. With it off, `stats_t` has neither field, the
  link carries no dial counters, and a failed dial logs nothing. The choice is made at compile
  time, so a link pays nothing for observability the application did not ask for.
  `esp_ws_client_link_t::kDialStats` reports the setting.
  **Migration:** code that reads `stats().dial_attempts` or `stats().dial_failures` sets
  `CONFIG_LIBTRACER_WS_CLIENT_DIAL_STATS=y` in its `sdkconfig.defaults`. Without that, the
  read fails to compile.
- **BREAKING — per-message traffic counters are opt-in, per image
  ([#1663](https://github.com/avatarsd-llc/libtracer/issues/1663)).** New Kconfig option
  `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS`, default `n`. `link_counters_t` splits in two. The
  drop half (`tx_drops`, `rx_drops`) and `connected_at_us` are always present. The traffic
  half (`rx_frames`, `rx_bytes`, `tx_frames`, `tx_bytes`, `last_rx_us`) exists only with the
  option on. It was bumped on every delivered or written message: the client took its
  counter mutex per frame, and the server took its link-wide `peers_m_` and read the timer
  per received message. With the option off, the fields are absent, neither success path
  takes a lock or reads the clock for them, and `esp_ws_client_link_t` carries no counter
  mutex at all: its drop count and connect-edge facts are now relaxed atomics, in both
  settings. `tr::net::kLinkTrafficStats` reports the setting.
  **Migration:** code that reads `c.rx_frames`, `c.rx_bytes`, `c.tx_frames`, `c.tx_bytes` or
  `c.last_rx_us` (from `esp_ws_client_link_t::stats()` or `httpd_ws_link_t::peer_stats_t`)
  sets `CONFIG_LIBTRACER_LINK_TRAFFIC_STATS=y` in its `sdkconfig.defaults`. Without that,
  the read fails to compile.

- **BREAKING (inherited from core) — the pin ratio is gone; chip targets copy always.** Core
  replaced `set_pin_payload_ratio` / `kPinPayloadRatio` with an absolute copy-or-share threshold
  (RFC-0028 slice 5). The generated `config_override.hpp` now sets
  `kShareThresholdBytes = SIZE_MAX` — copy every written value, never borrow an RX pool slot —
  which is exactly the never-pin posture chip builds shipped before. An application that wants a
  zero-copy store on one vertex declares it with `vertex_policy_t::share_threshold_bytes`. The copy
  itself is now ONE block (header + bytes) from the graph's source instead of three. The
  `pin_bench` example's arms are thresholds (`A-copy`, `T64`, `T512`, `C-share`).

## [0.16.1] — 2026-09-29

### Changed

- **BREAKING (inherited from core) — chip targets bind the single-writer LKV slot**
  ([#1618](https://github.com/avatarsd-llc/libtracer/issues/1618)). Core removed
  `sp_atomic_slot_t`, the spin-locked slot every chip build used by default. On a
  priority-preemptive scheduler that spin could hang a task in the watchdog. The generated
  `config_override.hpp` now sets `kSingleWriter = true`,
  `reader_guard_t = tr::esp::critical_guard_t` and `lkv_slot_t = single_writer_slot_t` on every
  chip target. The `linux` target keeps core's default, `single_writer_slot_t` over the host `mutex_guard_t`. The new header
  `libtracer_esp/critical_guard.hpp` defines the guard: a `portENTER_CRITICAL_SAFE` section on
  one shared portMUX, so it is ISR-safe. An application that publishes one vertex from two tasks
  is still memory-safe, because the guard serializes writers too. `kSingleWriter` is the contract
  that later value-path work may rely on.

- **BREAKING (behaviour) — `esp_ws_client_link_t::send` enqueues then writes; a concurrent
  sender never waits on another sender's write** (RFC 0028 slice 2, fixes
  [#1619](https://github.com/avatarsd-llc/libtracer/issues/1619)). `send` used to hold
  `write_m_` across `esp_transport_write`, so while one task sat in a write to a peer whose
  window had closed, every other task publishing to the link queued on the mutex for up to a
  whole write budget (a quarter of the task-watchdog period). Delivery is in-call, so those
  were unrelated tasks. Now a sender that finds a write in flight copies its frame into one of
  `CONFIG_LIBTRACER_WS_CLIENT_TX_QUEUE_DEPTH` slots (new Kconfig, default 2) and returns at
  once; the writing task sends it after its own frame. Past the depth the frame is dropped and
  counted in `tx_drops`. Each slot grows to the largest frame queued in it (at most
  `tx_bytes`) the first time it is used and keeps that memory; `0` queues nothing. The task
  that is writing still waits on I/O for its own frame and for each queued frame it drains,
  each bounded by the write budget.

## [0.16.0] — 2026-08-29

### Added

- **`httpd_ws_link_t` takes an optional OWNING RX delivery mode — `rx_backend`**
  ([#1565](https://github.com/avatarsd-llc/libtracer/issues/1565)). One more trailing
  constructor argument on both constructors, defaulted to `nullptr`, plus the accessor
  `rx_backend()` and the `stats_t` field `rx_dropped_pool`. Name a bounded, caller-owned
  `tr::mem::mem_backend_t` — an ADR-0067 `pool_source_t` behind a `source_backend_t` is the
  shape, the same seam `tcp_transport_t` and its siblings already take — and an unfragmented
  inbound frame is `recv`'d STRAIGHT INTO a refcounted segment from it and handed up as an
  owning rope (`delivers_ropes()` flips to true, so `fwd_router_t::add_child` installs the
  rope receiver). A consumer that must keep the payload past the callback — publish it as a
  stored value, queue it to another task — then pays the ingress recv and nothing else,
  instead of the recv plus a second full copy out of the borrowed scratch on every frame.
  A reassembled FRAGMENTED message reaches the same owning sink, at one copy into a pool
  segment, so turning the mode on cannot silently starve a rope-only sink. **Borrowed
  delivery remains the default and is untouched**: with no backend named the RX path is
  byte-for-byte what it was, zero per-frame allocation included, and the frame-rate `deliver`
  seam gained nothing at all (the owning path is a separate function — the dispatch-inline
  cliff, #1223/#1250). A refusal by the injected source is a **named drop**
  (`rx_dropped_pool`, and `dropped_rx` through `transport_drop_stats_t`) with no heap
  fallback and no torn-down session; the pool's own `capacity`/`in_use`/`peak` stay the
  integrator's census to report. Two lifetime rules on the caller: the backend must outlive
  the link, and it must outlive every segment handed up from it — which can be longer,
  because the whole point is that the sink may keep one.

- **`httpd_ws_link_t` takes an optional BOUNDED LARGE TX size class — `tx_large_bytes` ×
  `tx_large_slots`** ([#1566](https://github.com/avatarsd-llc/libtracer/issues/1566)). Two new
  trailing constructor arguments on both constructors (port-binding and adopting), defaulted to
  `0`/`0`, plus the accessors `tx_large_bytes()`, `tx_large_slot_capacity()`,
  `tx_large_in_use()` and the `stats_t` fields `tx_large_dropped` / `tx_large_peak`. Until now
  a frame past `tx_inline_bytes` (1600 B by default) took a per-frame, per-subscriber
  `new (std::nothrow) std::byte[total]`; that is right for a rare oversize reply and wrong for a
  *steady stream* of moderately large frames — a periodic state snapshot fanned to several
  subscribers at tens of Hz put N × rate multi-KB allocations per second on an embedded heap for
  a working set that was small and perfectly predictable. Declaring a class routes the band
  `(tx_inline_bytes, tx_large_bytes]` through a small pool instead, allocation-free, and demotes
  the heap arm to the exceptional tail past it. Exhaustion is the existing
  [#949](https://github.com/avatarsd-llc/libtracer/issues/949) named drop — counted at the link
  and again as `tx_large_dropped` — and never a heap fallback, which would hand back the exact
  footprint the declaration bounds. **There is no library default and no Kconfig knob**: the
  band is a property of the deployment's payloads and its cost is RAM this component may not
  spend on a node's behalf. A link that declares nothing is byte-for-byte the link that shipped
  before, including for every frame that fits `tx_inline_bytes`; a declaration that cannot be
  honoured (a slot no wider than the inline capacity, a count of zero, a failed allocation) is
  inert, logged once, and reported as `0` so an operator reads the class the link is really
  running.

- **`CONFIG_LIBTRACER_SELF_HEAL_LINKS` and `CONFIG_LIBTRACER_SELF_HEAL_WORKER_STACK` — the
  link-liveness engine is now excludable, and its worker's stack sizable**
  ([#1470](https://github.com/avatarsd-llc/libtracer/issues/1470)). `self_heal_link.cpp` became
  an unconditional component source at v0.14.0, so the RFC-0014 S5 engine linked into every
  image whether or not the node could reach one — measured by the reporter on an ESP32-C6:
  **4,336 B** of reachable `self_heal_link_t` symbols out of a +6,224 B image bump, and **0 B**
  of `.dram0.bss`. Turning the first bool off drops the TU **and** writes
  `kSelfHealLinks = false` into the generated `libtracer/config_override.hpp`, so the two
  selectors are driven by one symbol and cannot disagree on this component. Defaults `y`: a
  stock image is byte-identical to before.

  **The built-in kinds now ask for the engine** ([#1548](https://github.com/avatarsd-llc/libtracer/issues/1548)):
  `udp`/`tcp`/`ws` DIAL connections are engine-managed. An ESP node that stages its links with
  `provide_link` bypasses the factory catalog entirely, so on such an image the engine is still
  unreachable and turning this off is a pure saving; an ESP node that creates connections from
  config now reaches it. With it off, the built-ins read the same symbol at their own
  registration site and declare eager construction — they are NOT refused. The **refusal** (the
  kind is not catalogued; a `SPEC` naming it answers `SCHEMA_NOT_FOUND`) applies to a
  third-party kind that asks for `self_heal_dial` on an image that does not carry the engine,
  which is still never a quiet downgrade to eager construction.

  The second is the reporter's other ask and the one that made the engine unusable here
  independently of flash: the worker was a bare `std::thread`, which on IDF takes
  `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT` from the heap **per link** — 12,288 B on the
  reporter's sdkconfig, on a board with ~76 KB free. It is now spawned through
  `pthread_create` with `pthread_attr_setstacksize`, the mechanism `posix_endpoint_t` and
  `socketcan_link_t` already use, so the size is a plain integer knob. `0` (the default) means
  the platform default and touches no attribute at all.

### Changed

- **BREAKING (inherited from core) — `graph_t` now takes ONE injected
  `tr::mem::block_source_t`** ([#873](https://github.com/avatarsd-llc/libtracer/issues/873)
  phase 1). A device recipe that wired the graph's `mr`, `value_backend` and `ctl` separately —
  the "one slab, whole stack" spelling this component exists to make possible — now points a
  single `tr::mem::pool_source_t` at the constructor and gets all three channels bounded by that
  one slab: `graph_t g{pool};`. `critical_pool.hpp`'s guidance is unchanged in substance (the
  peer-reachable byte seams still want the DRAM-critical pool); what changes is that the graph's
  share of them is one argument instead of three. The bundled examples construct
  `graph_t` with no argument and are unaffected. The LKV hazard-slot nodes still allocate on the
  global heap — core's phase 2 measured that migration off its own gate and **reverted** it, so
  that is now a documented carve-out rather than pending work, and a device recipe cannot bound
  them.

- **(inherited from core) Two more channels reach the injected slab, and a segment costs one
  block instead of two** ([#873](https://github.com/avatarsd-llc/libtracer/issues/873) phase 3).
  A device that injects a `tr::mem::pool_source_t` gets two changes it can see in its slab
  census. The graph's **read-back encoders** — `:point`, `:settings`, `:acl`, `:children`, the
  identity record and the rest — now mint their segments from that slab instead of the global
  heap, so a peer's READ is charged to the deployer's memory like every other channel; size the
  slab for it. And `source_backend_t` draws the `segment_t` control block and the payload in
  ONE block rather than two, which on a size-classed `pool_source_t` removes one class
  allocation and one rounding per segment. No component API changed.

### Removed

- **BREAKING — connections are no longer created through `/net:children[]`**
  ([#492](https://github.com/avatarsd-llc/libtracer/issues/492) S7,
  [RFC-0014](../../../../docs/spec/rfcs/0014-creator-endpoint-connection-lifecycle-and-link-liveness.md)
  Amendment 4). The `client` and `listener` child types are gone from the core, so a device
  recipe that wired its links with `write /net:children[] += SPEC{type, name, config}` — the
  spelling this component's README and `full_node` example both carried — now gets
  `SCHEMA_NOT_FOUND`. The recipe is: declare the module with
  `transport_vertex_t::register_module(module, kind, role)`, then
  `write /net/<module>/conn <- SPEC{name, config{…}}`. Removal is `NAME{name}` to the same
  vertex. The `role` config key went with the catalog type it overrode — the role is the
  module now. This is a **core** change; the component inherits it, and the ESP-side seams
  (`provide_link` staging, `defer_recv`, `httpd_ws_link_t`, `twai_link_t`) are unaffected apart
  from which write arms them. `examples/full_node` and the component README ship the migrated
  recipe.

## [0.15.1] — 2026-08-23

### Fixed

- **v0.15.0 does not boot on this component — fixed** ([#1532](https://github.com/avatarsd-llc/libtracer/issues/1532)).
  The component itself is unchanged; the defect and its fix are in the core it packages
  (see [cpp/core/CHANGELOG.md](../../../core/CHANGELOG.md)), but ESP-IDF is the **only** platform
  where it bites, so it is recorded here too. v0.15.0's control-plane ownership stamp called
  `std::this_thread::get_id()` — `pthread_self()` on IDF — which **asserts** for any task that
  is not in the `esp_pthread_t` registry. Every `xTaskCreate` task qualifies, **the IDF main
  task running `app_main` included**, so an application that touches the control plane from a
  native task aborts silently at boot under the default
  `CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_SILENT=y` and is rolled back by the OTA watchdog —
  which pins a deployed fleet on v0.14.0. With IDF's assert compiled out the failure is worse
  than a reset loop: `pthread_self()` answers `NULL`, matching the unowned sentinel, and every
  native task reports itself the owner of an unowned mutex. `tr::detail::this_thread_id()` now
  answers `xTaskGetCurrentTaskHandle()` on ESP-IDF. **Upgrade from v0.15.0 to v0.15.1; do not
  deploy v0.15.0.** A new object-level gate (`tools/check_esp_thread_id.py`, run in the
  esp-idf `full_node` job) fails the build if `pthread_self` reappears in the affected
  translation units — a successful compile never proved anything here.

## [0.15.0] — 2026-08-23

### Added

- **`esp_ws_client_link_t::drop_stats()`** — the client link now answers the #932
  interface-level drop seam, closing the last half of
  [#1503](https://github.com/avatarsd-llc/libtracer/issues/1503)'s finding 5. It shipped
  the RICH half of that contract (`stats()`) without the GENERIC one, so a consumer holding
  only a `transport_t&` — which is what `fwd_router_t` and every kind-agnostic host hold —
  read ZERO drops from a link that was counting them, and read them again the instant it
  swapped in `httpd_ws_link_t`. A **projection**, never a second tally: `dropped_rx` is
  `dropped_rx()`, `dropped_tx` is `stats().c.tx_drops`, and `malformed_rx` is honestly `0`
  because this link's framing is the IDF transport's and it never classifies a message as
  protocol-malformed — the all-zero #932 default exists so a link need not fabricate one.
- **`esp_ws_client_link_t::rx_capacity()` / `tx_capacity()`** — the `cpp/core/STYLE.md`
  §Introspection spellings of the two ceilings `rx_bytes()` / `tx_bytes()` already
  reported. `rx_bytes` meant a CAPACITY here and TRAFFIC in `link_counters_t`, which is one
  of the naming collisions #1503's census enumerated; `capacity` is the vocabulary's word
  for "the effective ceiling that produced the refusal". `rx_bytes()` / `tx_bytes()` are
  unchanged and stay — #1160's pairing rule is satisfied by either name.

### Changed

- **`link_stats.hpp`'s scope note is finished** rather than left half-corrected: both links
  that publish a `link_counters_t` now also override `drop_stats()`, so the generic seam
  and the rich block can no longer disagree, and the note says so. The part that is still
  true is kept and sharpened — core's hot `deliver_remote` path grew no counter, and
  `fwd_router_t` grew per-SEAM counters (the ADR-0079 shape), not per-child accounting.

## [0.14.0] — 2026-08-21

### Changed

- **`httpd_ws_link_t::ok()` answers `false` on a target that closed the ADR-0044 bus
  module out** (`tr::graph::default_config_t::kBusLinks = false`,
  [#375](https://github.com/avatarsd-llc/libtracer/issues/375) deliverable 3). This link is
  peer-named by construction — it serves many browser sessions and names each one — so it
  has no flat mode to be demoted to, and a build that declared it carries no bus facet
  cannot serve it. The refusal rides the came-up predicate every caller already checks
  rather than a `static_assert`, because the component compiles this TU unconditionally and
  a hard error would break builds that never construct the link. **At the default binding
  (`kBusLinks = true`) nothing moves**: the `if constexpr` is discarded and `ok()` is
  `handle_ != nullptr`, the predicate it always was.

### Fixed

- **`esp_ws_client_link_t` teardown no longer pays for a dial it cannot cancel**
  ([#1058](https://github.com/avatarsd-llc/libtracer/issues/1058)). A destructor that landed
  while the recv thread was inside `esp_transport_connect` used to inherit the whole dial
  bound — half a task-watchdog period, 2500 ms at the 5 s default. `esp_transport_connect`
  still takes no cancellation (IDF offers none, and `esp_transport_get_socket` cannot even
  name a descriptor while the dial is in flight), so the dial is not interrupted: it is
  CONDEMNED. The destructor marks the in-flight dial and **detaches** the recv thread
  instead of joining it, and the orphaned dial releases its own transport pair when the
  call finally resolves — success closes then destroys, failure destroys. **The numbers**:
  worst-case teardown falls from `kDialTimeoutMs + kWriteBudgetMs` to
  `kPollMs + kWriteBudgetMs` — 3748 ms → 1448 ms at the 5 s watchdog fallback — and a
  teardown landing mid-dial specifically goes from up to 2500 ms of blocking transport call
  to none at all (two uncontended mutex acquires and a detach). **The cost, stated because
  it is real**: a condemned link's recv thread outlives its destructor by up to
  `kDialTimeoutMs`, holding the stack it already had — no new thread is created and the
  peak thread count per link is unchanged, but N links destroyed inside one dial bound
  retain N recv-thread stacks for the remainder of it. No public API change: the header
  gains a private nested `dial_t` slot (one `std::shared_ptr` + one `std::mutex` + three
  string copies of the dial's own inputs, per link) and its threading note now states the
  new worst case and its derivation.

## [0.13.0] — 2026-08-16

### Changed

- **BREAKING — `twai_link_t` follows the `can_link_t` seam's new two-phase lifecycle: the
  dispatch thread is spawned by `start()`, not by the constructor**
  ([#1186](https://github.com/avatarsd-llc/libtracer/issues/1186)). Construction still brings
  the on-chip controller up exactly as before (pins, bitrate, queues, callbacks,
  `twai_node_enable`), so `ok()` means what it always meant and TX is live on return — but
  nothing pops `rx_queue_`, and hence nothing invokes the registered `rx_fn_t`, until
  `start()`. Nothing is lost by the split: the rx-done ISR keeps filling that queue meanwhile,
  the ESP-side counterpart of the kernel socket buffer `socketcan_link_t` relies on. `start()`
  is idempotent and a no-op on a controller that never came up. **Migration**: a caller that
  owns the link directly must call `link->start()` after `link->on_receive(...)`; a link handed
  to `transport_can` needs no change — the transport drives both phases. The
  `twai_link_config_t::stack_size` knob is unchanged; it is now spent at `start()` rather than
  at construction. See [cpp/core/CHANGELOG.md](../../../core/CHANGELOG.md) for the seam itself.

### Fixed

- **`httpd_ws_link_t` no longer closes a handshake-authenticated peer that has said nothing —
  such a session now claims its slot AT THE 101**
  ([#1334](https://github.com/avatarsd-llc/libtracer/issues/1334)). A session the three-valued
  admission predicate answered `ADMIT_AUTHENTICATED` for used to be recorded as a row in the
  pending-handshake ledger #1247 introduced, and that ledger's only two retirement paths are
  the lazy first-frame claim and the deadline sweep. A peer entitled to be silent — a link
  established ahead of demand, a subscriber that only ever receives, an idle control channel —
  takes neither, so the sweep closed it with `kCloseAuthTimeout` at `auth_deadline_ms`; it
  reconnected, took a fresh row with a fresh deadline, and the loop ran forever. A native
  dialer cannot escape it by speaking: presenting a credential IN-BAND is exactly the thing it
  has no way to do, which is why #1245 gave it a handshake verdict in the first place.

  **What changed.** The claim body is factored into one `claim_session` reached from two edges.
  An `ADMIT_AUTHENTICATED` verdict claims its slot in `ws_pre_handshake`, before the 101, and
  never enters the ledger at all: `auth_pending` is false and **no deadline is armed** — not
  suppressed, unarmed — so the sweep has nothing to find. Every other session is claimed
  lazily on its first frame, ledger-bound and swept, exactly as #1247 left it. The
  slot-reclamation `free_ctx`, the per-socket policy, the stack sample and the #1223 arrival
  seam all move with the claim, so a session claimed at the 101 is indistinguishable from one
  claimed at a frame from there on; the two edges are mutually exclusive per connection.

  **The alternative was ruled out**, not overlooked: exempting pre-authenticated rows from the
  sweep leaves rows nothing ever retires (a socket closing does not retire one), so 24 idle
  pre-authenticated links would fill the fixed ledger and every subsequent upgrade — including
  plain `ADMIT` ones — would be refused. That is the same deployment, with a link-wide
  admission stall instead of a per-socket reconnect loop.

  **Observable surface.** (1) A session now EXISTS before its first frame for this verdict:
  it is enumerable, resolvable and countable from the 101, and its `connected_at_us` is stamped
  there — more accurate, not less. (2) `max_peers` is charged at the 101 for this verdict, so a
  link at its cap refuses the upgrade outright (`peers_refused` +1, counted exactly once)
  rather than admitting the peer and killing it `auth_deadline_ms` later; the claim reaps
  expired sessions first, so an already-expired squatter cannot spend the slot. (3) The ledger
  now holds only sessions whose entitlement is *not yet* known, which is what
  `kMaxPendingHandshakes` always described. `pending_handshake_t::preauthenticated` is gone
  along with the `bool` parameter of the private `note_pending_handshake`; the public
  `kMaxPreauthenticated` alias is unchanged.

- **`httpd_ws_link_t`'s authentication deadline now bounds a socket that upgrades and then
  says NOTHING** ([#1247](https://github.com/avatarsd-llc/libtracer/issues/1247)).
  `docs/reference/16-websocket-session-auth.md` names "open sockets, say nothing" as the exact
  attack the deadline exists to stop, and that was the one case it did not cover: measured at
  8 s still open, no close code, against a documented 2000 ms deadline. The cause is a domain
  mismatch, not an off-by-one — `esp_http_server` answers the handshake internally and this
  link claims a `session_t` LAZILY on the peer's first data frame, so a peer that completes the
  101 and sends nothing has no session, never sets `auth_pending`, and the sweep of `slots_` has
  literally nothing to walk. The sweep was auditing the resource allocated lazily instead of the
  one that is actually scarce: on an embedded node a server sized for ten sockets is spent by
  ten silent upgrades, none of which ever costs the attacker a credential or a frame.

  **What changed.** The pre-handshake now opens a row in a fixed-size per-socket ledger
  carrying that socket's deadline (and, as before, the `ADMIT_AUTHENTICATED` verdict of #1245);
  the deadline sweep walks it alongside `slots_` and closes an un-spoken socket on the raw
  descriptor with the same `kCloseAuthTimeout`, counted in `stats_t::auth_expired`. The row is
  consumed the moment the socket speaks, so exactly one of the two mechanisms bounds a
  connection at any instant. The close is guarded by the server's own `httpd_ws_get_fd_info`,
  the same second opinion `tx_work` takes, so a row left by a socket that already hung up
  cannot shut down whoever was accepted onto the recycled descriptor. **A link with no auth
  hook records nothing and is unaffected**: a silent upgraded socket remains the HTTP server's
  business, exactly as before.

  **A full ledger REFUSES the handshake** — `ws_pre_handshake` answers `ESP_FAIL`, no 101 is
  written, and `stats_t::peers_refused` counts it. This is a behaviour change from #1246, where
  a full record set evicted a row and the affected session merely degraded to `ADMIT`: the row
  now carries that socket's deadline, so a missing row is a socket nothing can ever close, and
  eviction would fail OPEN on the scarcer resource. The alternative considered and rejected was
  sizing the ledger so overflow is "unreachable by construction" and asserting the invariant —
  an invariant checked by reasoning rather than by the build, and on an MCU an `assert` is an
  `abort()` in the field, on a node whose entire premise is that exhaustion is answered **by
  value** (ADR-0065's nothrow `try_alloc`; the egress store that drops and counts a frame rather
  than truncating it or dying). Refusal is also the only arm a test can exercise AND ablate; the
  host suite drives the ledger to its bound, asserts the refusal, and reddens when the refusal
  is removed.

  **Public surface.** `kMaxPreauthenticated` is renamed `kMaxPendingHandshakes` — the ledger
  now holds a row per pending handshake rather than only per pre-authenticated one — with the
  old name kept as an alias so an embedder that read the 0.12.0 constant still compiles. The
  bound and its consequence are documented on the type. Nothing else moves: no new constructor
  argument, no new Kconfig knob (the deadline is already one), and the three rows of #1247's
  measured table that were already correct are unchanged.

- **`httpd_ws_link_t::peer_link()` now returns a PER-RESOLUTION handle, closing the
  `[resolve -> mint]` misdelivery window**
  ([#1013](https://github.com/avatarsd-llc/libtracer/issues/1013)). The half of #954 the
  0.10.0 entry below explicitly left open. Until now `peer_link` handed back a facade owned
  by the peer SLOT — one object for the link's life — so it had no identity of its own and
  the directed `send()` re-read the slot's generation when it finally ran. A caller
  resolves a peer at one end of a forward hop and sends at the other, with label and gather
  work in between; on a single-core MCU the httpd task can be scheduled in that gap, close
  the session and accept another onto the same descriptor AND the same recycled slot — a
  browser reload — and a generation minted after that swap describes the STRANGER. Every
  downstream check then passed by construction, and one authenticated session's directed
  FWD reply was written into another's socket. Machine-verified, and now pinned by the
  host suite (`httpd_ws_session_identity_test`, cases 6-9).

  The generation is **captured at the resolve**, under `peers_m_`, and carried by the
  returned handle; a send only ever COMPARES it and never re-reads the slot's. A session
  that departed in between fails that comparison, so the frame is dropped and counted
  (`stats_t::tx_to_dead_peer`) exactly as a send to an already-departed peer is. Stamping
  the shared per-slot object at resolve time was rejected rather than shipped: two callers
  resolving one slot at different generations overwrite each other's stamp, which narrows
  the window while reading like a closure.

  **What callers see.** The return type is unchanged (`transport_t*`), and the
  `bus_link_t::peer_link` contract is unchanged — resolve per use, do not cache the pointer
  across a possible departure. Two resolutions of the same LIVE session still answer with
  the same object (they saw the same generation, so sharing is safe); resolutions either
  side of a departure no longer do. `peer_link` can now also answer `nullptr` for a peer
  that IS live, in the one case where the handle pool cannot be grown — an honest "no such
  peer" the caller drops and counts, never a handle that might name the wrong session.

  **Cost.** The handles come from a per-link pool grown on demand to the peer population
  and recycled through a quarantined free list, so a forward hop's resolve allocates
  nothing in steady state — the same shape the TX slot pool and the peer slots already use,
  and no per-hop global-heap traffic. One handle is 20 B on a 32-bit chip (~32 B with the
  pool's owning pointer and the allocator's block overhead), the pool holds at most
  `open sessions + 4`, and each session slot gives back the 12 B its embedded endpoint used
  to occupy: about +20 B per concurrent peer plus ~128 B fixed for the quarantine.

## [0.12.0] — 2026-08-14

### Added

- **`httpd_ws_link_t::close_peer()` — a listener can now drop ONE inbound session by name**
  ([#1146](https://github.com/avatarsd-llc/libtracer/issues/1146)). The "revoke this
  controller" action, matching what core's `slot_server_t` has always offered; previously
  the link inherited `bus_link_t`'s `false`, so the capability was absent. Callable from any
  task, and it keeps the base contract HONESTLY: `true` means the teardown really was
  initiated. It cannot close in-call — `esp_http_server` owns the descriptor's lifetime on
  its own task, and an off-task `shutdown` of a stale fd lands on whoever inherited the
  number (#954) — so the close is marshalled onto the httpd task like every send, and the
  return value is `httpd_queue_work`'s verdict. That verdict is only trustworthy above the
  component's ESP-IDF floor (`>=5.5.5`), where the control-mbox slot is reserved through a
  counting semaphore before the `sendto`: below it a full queue was binned inside lwIP while
  still reporting success, which would have made `true` a lie told precisely when the queue
  is fullest, i.e. when a stalling peer most deserves revoking (#949). A refused enqueue is
  a plain `false` with the session untouched, so a caller may retry. The queued item carries
  the session's `(slot, generation)` identity minted at the call — never a name or a
  descriptor, because `p<slot>` is a pure function of the slot index and a reclaimed slot
  re-earns it — so a peer that departs before the item drains cannot have its successor
  closed in its place. The peer is told why: a CLOSE frame carrying the new
  **`httpd_ws_link_t::kCloseRevoked`** (4403, mnemonic for HTTP 403), distinct from
  `kCloseAuthFailed`/`kCloseAuthTimeout` because a revoked client should stop reconnecting
  rather than re-prompt or retry. The departure reaches the routing plane through the
  ordinary `free_ctx` seam, so subscriber-edge eviction is unchanged. A FLAT link still
  answers `false` — it has one routing identity for every tab it carries.

- **`httpd_ws_link_t::tx_reply_reserve()`**
  ([#1218](https://github.com/avatarsd-llc/libtracer/issues/1218)) — TX work slots held
  back for sends issued ON the httpd task, **additional to `tx_slot_capacity()`**. The
  in-call sender is the one claimer that cannot wait for a slot (the task that frees them
  is the task asking), so the guarantee that a request's reply always finds one is now a
  slot no other sender can take, rather than a shortened pool for everybody else. Read
  `tx_slots_busy()` against `tx_slot_capacity() + tx_reply_reserve()`: that sum is the
  link's total slot count, and the depth a send issued on the httpd task can reach.

- **A handshake can now authenticate its own session:
  `httpd_ws_link_t::set_admission_verdict_cb`**
  ([#1245](https://github.com/avatarsd-llc/libtracer/issues/1245)). The three-valued form of
  the admission predicate — `REFUSE` / `ADMIT` / `ADMIT_AUTHENTICATED` — where the third
  verdict says the opening GET already carried a credential this node accepts, so no
  authentication frame is asked for and no deadline is armed for that session. Without it
  #1184's two seams do not compose in the one deployment that motivated the frame: a node
  serving BOTH browsers (which cannot present a header, hence the frame) and native dialers
  (`esp_ws_client_link_t`, which presents a header and has no way to send a frame). Installing
  an auth hook put EVERY session into the unauthenticated state, so every dialer of such a
  node was closed with `kCloseAuthTimeout` however good its header credential was — and the
  hook could not work around it, `auth_fn_t` being handed a payload and no session identity to
  attach a handshake observation to. **Additive**: `set_admission_cb` is untouched, a link
  with no auth hook is unaffected by any verdict, and the new predicate is a SEPARATE method
  rather than an overload precisely so `set_admission_cb(nullptr, nullptr)` does not become
  ambiguous. The verdict is carried from the pre-handshake to the lazy first-frame claim (the
  slot does not exist at the first, and only this link spans the two) through a fixed-size
  per-socket record set, `kMaxPreauthenticated`; an overflow, or a handshake whose peer never
  sends a frame, degrades to `ADMIT` — the session is asked for a credential, which is the
  fail-CLOSED direction.

- **`httpd_ws_link_t` gains a post-handshake authentication frame**
  ([#1184](https://github.com/avatarsd-llc/libtracer/issues/1184)), so a BROWSER can
  authenticate a graph session. The `WebSocket` API cannot set request headers, so the
  existing `set_admission_cb` predicate — which reads the opening GET — is unreachable from
  a browser, leaving embedders a cookie-minting HTTP endpoint or the credential in the URL
  query string (a leak into logs, history and referrers). The new `set_auth_cb` installs an
  in-band check that runs on the session's first data frame(s) instead. Header-based
  admission is unchanged and both may be installed at once.
  - The payload is **opaque** to the link and handed to the hook verbatim: the frame is a
    permanent CARRIER, not a token format. The hook answers `ACCEPT` / `CONTINUE` / `REJECT`
    (`auth_verdict_t`) with an optional reply payload, so a multi-round-trip handshake — the
    ed25519/Noise direction — rides the same frame later with no format change.
  - Until it is accepted a session is admitted at the transport level and **served nothing**:
    its frames go to the hook and never the graph, and it is absent from `enumerate_peers`,
    `enumerate_peer_stats` and `peer_link`, and skipped by every broadcast.
  - `auth_result_t::subject` binds a session identity, published through the new
    `peer_stats_t::subject`. What it means to a handler stays
    [#375](https://github.com/avatarsd-llc/libtracer/issues/375)'s question.
  - Both constructors take a new trailing `auth_deadline_ms` (0 = `kDefaultAuthDeadlineMs`).
    A session that has not authenticated within it is closed — an unauthenticated peer now
    reaches a slot, which it never could before, so the window it may hold one is bounded.
    Enforced by a periodic `esp_timer` sweep AND synchronously at the claim edge, so an
    expired session can never be the reason a live peer is refused.
  - Two application-range close codes, `kCloseAuthFailed` (4401) and `kCloseAuthTimeout`
    (4408), written to the peer BEFORE the socket is shut down. New `stats_t::auth_rejected`
    and `stats_t::auth_expired` count the two causes separately.
  - Described in [docs/reference/16-websocket-session-auth.md](../../../../docs/reference/16-websocket-session-auth.md).

- **The two chip-native WebSocket links are configurable, and their effective values are
  readable** ([#1160](https://github.com/avatarsd-llc/libtracer/issues/1160)). Every number
  governing them used to be a `constexpr` in an anonymous namespace with no knob, no
  argument and no accessor — including the three that ARE the per-link static RAM
  (~8.4 KiB/link), on a target where the same CMakeLists derives 896 B of stripe padding
  rather than asking. Split knob by knob:
  - **RAM-bearing → constructor arguments** (per-LINK, because a Kconfig value is
    per-image and two links in one image serve different peers — the shape
    `esp_ws_client_link_t` has always had for `rx_bytes`/`tx_bytes`). Both
    `httpd_ws_link_t` constructors take three new trailing arguments,
    `rx_scratch_bytes` / `tx_pool_slots` / `tx_inline_bytes`, each `0` = "take the
    default" (the same idiom `send_timeout_ms` and `auth_deadline_ms` already use). The
    defaults are published as **`kDefaultRxScratchBytes`** (2048),
    **`kDefaultTxPoolSlots`** (4) and **`kDefaultTxInlineBytes`** (1600), so nothing
    about a stock link changes.
  - **Readable**: new **`httpd_ws_link_t::rx_scratch_bytes()`**,
    **`tx_inline_bytes()`** and **`buffer_bytes()`** (the whole per-link buffer cost, what
    a RAM audit asks for), plus **`esp_ws_client_link_t::rx_bytes()`** / **`tx_bytes()`**
    and **`esp_ws_client_link_t::timing()`** — the five blocking bounds the client rides.
    A node reporting an inbound-drop streak can now name the ceiling that produced it.
  - **Client timing → Kconfig** (per-image: recv-loop cadence and re-dial policy, no
    per-link RAM behind them): `LIBTRACER_WS_CLIENT_READ_TIMEOUT_MS` (100),
    `LIBTRACER_WS_CLIENT_POLL_MS` (200), `LIBTRACER_WS_CLIENT_RECONNECT_BACKOFF_MS`
    (1500). Defaults are the historical literals.
  - **Deliberately still fixed**, each now saying why next to itself: the consecutive-TX-drop
    strike cap (a brokenness DETECTOR, and a divisor of the derived send bound — a knob over
    it would let an embedder disable the protection that keeps one stalled peer from parking
    the httpd task), the inbound frame ceiling (bounds an abuse case, costs no RAM), the
    socket slack and the assumed peer cap (already reachable through `max_peers`), the
    teardown drain bounds, and the client's dial/write timeouts (DERIVED from
    `CONFIG_ESP_TASK_WDT_TIMEOUT_S`, which is itself a Kconfig one level up — a second knob
    could configure a node into a watchdog panic).

  **BREAKING (source):** `httpd_ws_link_t::tx_slot_capacity()` is no longer `static` — it
  reports the per-link depth. Call it on the link, or name `kDefaultTxPoolSlots` where no
  link is in hand. `tx_reply_reserve()` stays `static`.

### Changed

- **The component writes a `libtracer/config_override.hpp` FRAGMENT instead of rendering
  `config.hpp.in`** ([#1244](https://github.com/avatarsd-llc/libtracer/issues/1244),
  ADR-0068 §Erratum 1). It was the last consumer of core's template, which core itself
  stopped rendering in #1142; the template is now deleted. The generated fragment inherits
  `tr::graph::default_config_t` and states only the four knobs an ESP target changes —
  `kVertexLockStripes` (menuconfig `CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES`), `kCacheLineBytes`
  (derived from `CONFIG_FREERTOS_UNICORE`), `kEdgePinSlots` (8) and `kSpinWaitSafe` (derived
  from `IDF_TARGET`: `false` on every chip, `true` on `linux`). The ACL profile, the LKV slot
  and the hazard reader slots are no longer restated here at all, because core's defaults are
  already what this component wants — so a knob added to `config.hpp` now reaches an ESP build
  at its new default, where before it had to be mirrored into the template by hand.
  **No configured value changed and no Kconfig option was renamed**; the generated directory
  still precedes `cpp/core/include` in `INCLUDE_DIRS`, which is what lets `config.hpp` find the
  fragment with `__has_include`.

- **A CONDEMNED session no longer counts toward `max_peers`.** The admission cap counted
  slot-table occupancy while every other question this link answers — `enumerate_peers`,
  `peer_link`, the fan-out — answers from reachability (#963), so a session the link had
  already refused to carry another frame for could turn a live peer away until httpd got
  round to reaping it (a select round when the server is healthy, unbounded when it is not,
  which is exactly when `condemn` is used). The cap now skips condemned slots.

### Fixed

- **`httpd_ws_link.cpp` now compiles with `CONFIG_LWIP_IPV6` off.** The #994 peer-endpoint
  rework sized its buffers from `INET6_ADDRSTRLEN` and decoded an `AF_INET6` `getpeername`
  unconditionally, but lwIP defines neither `sockaddr_in6` nor the v6 constant when IPv6 is
  disabled — an embedder with `CONFIG_LWIP_IPV6=n` (v4-only nodes are common on constrained
  builds) could not compile the component at all. The v6 arm is now compiled out under that
  config: `esp_http_server` binds `PF_INET` there, so `AF_INET` is the only family a peer
  can present and the v4 buffer bound is exact, not truncated. No behavior change with
  IPv6 on.

- **The in-call reserve no longer narrows the fan-out width**
  ([#1218](https://github.com/avatarsd-llc/libtracer/issues/1218)). 0.11.0 introduced the
  reserve by shortening the scan an off-httpd-task claimer was allowed, which took a slot
  from **every** producer, permanently, whether or not a reply was pending — so the
  outstanding-send bound a fan-out actually got was `tx_slot_capacity() - 1`. A publish
  sweep of exactly `tx_slot_capacity()` destinations, which had always fit and delivered at
  the offered rate, therefore had to wait for the drain on **every pass**; on a unicore
  target that drain cannot happen while the producer is running, so the wait expired, the
  last destination of the sweep was dropped, and the futility latch then suppressed further
  waits for a full send occupancy — a permanently starved tail plus a producer stalled a
  send bound per latch cycle. The reserve is now `tx_reply_reserve()` slots **past** the
  pool, and an in-call send takes it FIRST, so a reply in flight leaves the pool's whole
  depth claimable. What #1187 bought is unchanged: a sweep wider than the pool still costs
  latency rather than its tail, and a delivery burst still cannot starve a request's reply —
  it now survives a burst holding the pool's **full** depth. The cost is one more TX slot
  of RAM per link (a work-item shell plus its inline payload capacity); a guarantee for a
  claimer that cannot wait has to be a slot nobody else can take.

## [0.11.0] — 2026-08-13

### Added

- **`esp_ws_client_link_t` gains a `defer_recv` constructor flag and a real
  `start_receiving()`** ([#1102](https://github.com/avatarsd-llc/libtracer/issues/1102),
  ADR-0081's defer-the-dial arm). Constructed with `defer_recv`, the recv thread is
  spawned but parks BEFORE its first dial until `start_receiving()` releases it — so a
  peer's push-on-connect can no longer be decoded into the not-yet-installed receiver
  slot and dropped silently. The latch is one-shot (reconnects are not re-gated: every
  re-dial happens on a link that was already armed) and `start_receiving()` is idempotent
  and safe on a link that never connected, matching `transport_vertex_t::make_connection`
  arming every link unconditionally. Default `false` keeps the historical dial-at-once
  ctor contract; the documented `provide_link` recipe gains the opt-in step, because
  there is no `ws` factory on a chip target to pass the flag for you — and an embedder
  that sets it and never arms the link (never issues the creating write) has a link that
  never dials, `ok()` false, all reconnect/keepalive machinery off.
- **`httpd_ws_link_t::stats_t` gains `tx_pool_waits`**
  ([#1187](https://github.com/avatarsd-llc/libtracer/issues/1187)) — sends that found the TX
  pool full and waited for the httpd task to free a slot, whether or not the wait then
  succeeded. Read it against `tx_pool_misses`: waits without misses is the pool doing its
  job as an in-flight bound (a wide fan-out paced by the drain, costing latency), while
  misses mean the httpd task did not free a slot within one send occupancy. The rest of
  `stats_t` is unchanged, and `drop_stats()` is unaffected — a wait is not a loss.

### Changed

- **A fan-out wider than the TX pool now costs latency, not its tail**
  ([#1187](https://github.com/avatarsd-llc/libtracer/issues/1187)). `httpd_ws_link_t`'s TX
  slot pool is an OUTSTANDING-SEND bound, but a producer task that walked its peer set
  without ever leaving the CPU could only fill it once: on a unicore target (ESP32-C6) the
  whole publish sweep was posted before the httpd task ran at all, so exactly the first
  `tx_slot_capacity()` destinations landed **every pass, in publish order**, and the rest
  of the peer set sat at a flat zero — 12 subscriber edges, 5 alive, reproduced
  bit-identically on two boards. A send issued from any task OTHER than the httpd task now
  sleeps in short turns until a slot frees, bounded by one slot occupancy (the per-socket
  send bound spent once per write leg — derived, not configured), and a whole sweep by one
  such bound; a send that is still unserved when the bound expires is dropped and counted
  exactly as before. Nothing is buffered to achieve this: the frame waits in the caller's
  own memory, in the caller's own call (ADR-0081 §1). A send issued ON the httpd task —
  a reply serviced in-call, or a push provoked by an inbound frame — cannot wait for a
  drain it is itself supposed to perform, so it still meets the pool's depth as a hard
  same-pass limit; one pool slot is now **reserved** for those in-call sends so a delivery
  burst can no longer starve a request's reply (the reported secondary effect, where a
  subscribe ack was lost and the requester timed out against a live edge). `kTxPoolSlots`
  is unchanged at 4 and remains a compile-time constant; making the RAM-bearing link
  constants settable is [#1160](https://github.com/avatarsd-llc/libtracer/issues/1160)'s
  ruled scope (ctor parameters), and this fix is deliberately independent of the depth
  chosen there.
- **BREAKING (semantic): `esp_ws_client_link_t::ok()` is now the CAME-UP predicate, and
  liveness moved to the new `link_up()` override**
  ([#1203](https://github.com/avatarsd-llc/libtracer/issues/1203), completing
  [#1059](https://github.com/avatarsd-llc/libtracer/issues/1059) on the chip-native links).
  Same declaration, different answer, so nothing breaks at COMPILE time — **read this
  before upgrading if you poll a chip WS client link.**
  - `ok()` used to return `connected_`, i.e. live state that reverts on every disconnect.
    Under the tree-wide ruling that is `link_up()`'s job, so this link had two liveness
    answers (its own and the base default `true`) and no came-up answer — the inverse of
    the contract every core transport already follows.
  - `ok()` now latches: false until the first dial + RFC 6455 handshake lands (forever, on
    a link constructed with `defer_recv` and never armed), true from then on for the rest
    of the object's life. `link_up()` answers liveness — true while a handshaken connection
    is standing, cleared by the recv loop's drop path, by `send()`'s failed/short-write arm
    and by the destructor, and true again after a re-dial.
  - **Migration:** an embedder polling `link->ok()` to decide whether the peer is reachable
    (to re-dial, to gate a publish, to drive a status LED) must move to `link->link_up()`.
    One gating on "did this link ever come up" is already correct and needs no change.
    `stats().up` is unchanged in meaning — it always reported liveness, and now says so.
  - Deliberately shipped in ONE release with the accessor's arrival rather than latched
    first and implemented later: a window in which both spellings answer liveness is a
    window in which a downstream site silently keeps working and then breaks.
- **`httpd_ws_link_t` overrides `link_up()` (#1203).** Its `ok()` was already the came-up
  predicate (the `httpd_handle_t` is published by the constructor and cleared only by the
  destructor), so nothing about it changes; what changes is that a link whose server never
  started no longer inherits the base default `true`. A multi-peer server still outlives
  any one peer — a session's departure does not move this, it is reported through the
  per-session eviction seam.
- **`twai_link_t::ok()` — documentation only (#1203).** It was already a came-up predicate,
  and there is no `link_up()` to add: the type is a `can_link_t` driver seam rather than a
  `transport_t`, so it is not on the `#1059` contract, and a bus has no closure concept
  anyway. The owning `transport_can` is the `transport_t` in that stack.

- **`tr::esp::portmux_sync_t` declares the new `is_nonblocking` policy trait (#928).** Core
  split the overloaded `is_isr_safe` into `is_isr_safe` (safe concurrent with an ISR) and
  `is_nonblocking` (no heap, no syscall, no OS wait), and made both `pool_sync_policy`
  requirements. The interrupt-disable section is `true` for both, so `tr::esp::critical_pool_t`
  keeps publishing `is_isr_safe = true` — it stays the ISR-safe pool the bare `mem::pool_t`
  never was.

## [0.10.0] — 2026-08-12

This component compiles the core C++ sources, so — unlike 0.9.1 — essentially all of
core 0.10.0 reaches it.

### Added

- **Picks up `transport_t::link_up()` (#1059).** The liveness question now lives on the
  transport base this component's links inherit: `tcp_transport_t`'s DIAL role answers it
  from the live fd, and the chip-native links (`httpd_ws_link_t`, `esp_ws_client_link_t`,
  `twai_link_t`) answer the base default until they carry their own liveness. Deliberately a
  relaxed atomic with no is-always-lock-free assertion — a 32-bit embedded core is exactly
  the target that ruling protected.

- **Picks up the wire-trailer timestamp writer (#1109).** `wire::stamp_ts` + the FWD plane's
  stamp preservation and terminus echo compile in, so an ESP node in a FWD path now
  preserves an outer TF=0 stamp verbatim and echoes a request stamp on every reply — RTT to
  and through a chip node becomes measurable with no clock sync. The forward hop's iovec
  budget grows one slot (`kFwdMaxIov` 9 → 10); no library-internal buffering is added.

### Changed

- **Picks up the core's wire-visible tightenings.** A kind-less connection `SPEC` matching
  no staged link now answers `TYPE_MISMATCH`, not `NOT_FOUND` (#1062); `graph::valid_segment`
  rejects the full reserved set `/ : . [ ] * ?` — brackets included — so a bracketed NAME now
  answers `INVALID_PATH` (#996); and read/write disclosure parity on nonexistent fields
  (#435) governs this node's `:settings.app` doors the same as every other terminus.

- **Picks up the tighten-only `max_frame` clamp (#1035).** The component's framed transport
  (`tcp_transport_t`, both roles) now resolves `:settings max_frame` through
  `length_prefix_framer::configured_cap`, so a config write can only narrow what this node
  buffers off the wire — on a heap-constrained chip target the 16 MiB protocol default being
  a ceiling rather than a suggestion is precisely the wanted direction.

- **Not this component: the PlatformIO WS exclusion (#984).** The `library.json` srcFilter
  change ships the *PlatformIO* espressif32 package with no WebSocket transport; this
  ESP-IDF component is the other packaging channel and is unchanged — it already builds the
  IDF-native WS links and never core's POSIX-socket pair (#947/#978). Noted here because a
  consumer choosing between the two channels should know WS-on-ESP32 now lives only here.

## [0.9.1] — 2026-08-10

### Changed

- **Picks up the core's `grammar::total_size_fits` split (#1177).** This component compiles the
  core C++ sources, so the change reaches it — and this is the target it was careful about.
  On a 32-bit target (`std::size_t` is 4 bytes on every ESP32 variant this component builds
  for) the compile-time dispatch selects `total_size_fits_narrow`, which is the #921 wrap-free
  subtractive chain **verbatim**. The rv32 overflow check against a hostile
  `length = 0xFFFFFFFF` is byte-for-byte what it was, and the "+1 instruction on a
  trailer-less header" cost #921 recorded still describes what this component compiles. The
  speedup #1177 measured is a 64-bit-host effect and does not apply here; nothing regresses.

- **Picks up the core's WebTransport handshake OOM scoping (#1108).** Only relevant to a build
  that opts into QUIC/WebTransport, which this component does not build by default.

## [0.9.0] — 2026-08-10

### Added

- **`httpd_ws_link_t::stats()` — the link-level failure tally (#953).** A new
  `stats_t` snapshot covering the drop classes that had **no session to charge** and were
  therefore invisible from every published surface: `peers_refused` (the admission
  predicate and the `max_peers` ceiling, both of which turn a peer away before it owns a
  slot), `sessions_condemned` (the only record of the link *killing* a session as opposed
  to a peer leaving), `rx_dropped_oversize` (the abuse cap, applied before the slot lookup
  — it had neither a log nor a counter), `rx_dropped_alloc`, `tx_to_dead_peer` (a frame
  aimed at a session that had already gone), and `tx_pool_misses`.

  `tx_pool_misses` is a **labelled subset of `enqueue_drops`, not a second tally** — the
  total is unchanged. It exists because the three causes folded into `enqueue_drops` mean
  different things: a pool miss is this link's own outstanding-send depth (read it against
  `tx_slot_capacity()`), while a refused enqueue names the shared control queue and an OOM
  names the heap. Their one log line said "queue refused / pool exhausted / OOM" and left
  the reader to guess.

  `enqueue_drops()` is unchanged and keeps working; `stats().enqueue_drops` returns the
  same number, and a test pins the two spellings together so they cannot drift.

  Two drops that were **entirely silent** — no log, no counter — now say so: the inbound
  abuse cap and the reassembly cap.

  **Scope note.** Most of what #953 reported as missing had already shipped: per-peer
  `rx_frames`/`rx_bytes`/`tx_frames`/`tx_bytes`/`rx_drops`/`tx_drops` are carried by
  `link_counters_t` through `enumerate_peer_stats`, `esp_ws_client_link_t` already has its
  own `stats()`, and #949 removed the unbounded heap fallback the issue's part B was
  written against. This change is the genuine residual.

  **Cost, measured** (`-Os`, the level the component ships at): `httpd_ws_link.cpp.o`
  `.text` **13079 → 13631 B (+552, +4.2%)**. Nothing was added to a per-frame path — every
  counter sits on a refusal, a teardown or a drop. `tx_work` and `queue_send` are byte-for-byte
  unchanged; `on_data_frame` moves **+23 B**, and that number is the point: it was **+350 B**
  until the two new log call sites were moved out of line behind `[[gnu::noinline]]`
  helpers, the same inlining trap #994 paid for. Compile is deterministic (two builds of
  the same source are byte-identical), so the A/A null here is exactly 0.

- **`httpd_ws_link_t::peer_named()`** — the `bus_link_t` mode-authority override (#889).
  The same constructed flag `bus()` keys off, published so the base can REFUSE its
  peer-named wiring calls (`set_peer_receiver`, `set_peer_rope_receiver`,
  `set_peer_down_notifier`) on a FLAT link: `bus_link_t` is a public base, so those setters
  are reachable by an upcast past the null `bus()`. This link's delivery and departure
  paths already read the flag directly, so nothing else about it moves.

- **`httpd_ws_link_t::kRequiredHttpdStack`** — the httpd task stack this link's in-call
  servicing needs (12288 bytes), promoted from a constant in the `.cpp`'s anonymous
  namespace to a public `static constexpr` on the class (#955). The port-binding
  constructor applies it itself; the ADOPTING constructor cannot — it takes an
  already-started server, so there is no `httpd_config_t` left to write and
  `esp_http_server` exposes no reader for a running server's config either. The figure was
  therefore unreadable by the one party who can act on it, which is how an integration came
  to start its shared `:80` server with 8192. Write
  `config.stack_size = tr::net::httpd_ws_link_t::kRequiredHttpdStack;` before `httpd_start`.

  The adopting constructor's documentation now also states the other two server-level
  settings the port-binding one establishes and it cannot — `lru_purge_enable = false` and
  a socket budget consistent with `max_peers` — and what each one costs when it is wrong.
  Neither can be verified from inside the link; they are stated where the person who can
  apply them reads.

- **`tr::net::link_counters_t`** (`libtracer_esp/link_stats.hpp`) plus
  **`esp_ws_client_link_t::stats()`** and **`httpd_ws_link_t::enumerate_peer_stats()`** —
  per-link passive traffic counters (#942): rx/tx messages and payload bytes, rx/tx drops,
  and `esp_timer` stamps for the last delivered message and for when the connection came
  up. Counts MESSAGES, not WebSocket fragments, so a client's `tx_frames` is directly
  comparable with the server's `rx_frames` across a link. The client's snapshot also
  carries `reconnects` (completed handshakes — the only externally-observable signal that
  a transient drop happened, since `drop()` deliberately suppresses `notify_down`) and
  `connect_ms` (the last handshake's duration; an upper bound on ~2 round-trips sampled
  only at re-dial, never an RTT). Server-side counters are per SESSION and are handed out
  with the slot's claim generation, so a consumer differencing successive snapshots can
  tell "same connection, N more frames" from "a different peer landed on that slot".

  `stats().c.rx_drops` is not a second tally: it is read from the existing
  `dropped_rx()` below, so the client link keeps exactly one inbound-drop truth.

  Scope is deliberately narrow — `transport_t` grows no `counters()` virtual and
  `fwd_router_t` no per-child accounting, because the only consumers are hosts that
  enumerate the two concrete link types they constructed themselves. A polymorphic hook
  would put a counter bump on core's hot `deliver_remote` path and buy nothing.

- **`httpd_ws_link_t::tx_slots_busy()` / `tx_slot_capacity()`** — TX work slot
  observability (#944): the pool's live occupancy and its size, so a caller can see the
  pool being starved rather than infer it from allocation pressure. (This entry originally
  also introduced `tx_strands()`; that accessor was removed again before release — see the
  BREAKING section above — and neither it nor the sweep it reported on ever shipped in a
  tagged component.)

- **`esp_ws_client_link_t::dropped_rx()`** — inbound messages the receive path refused,
  spelled the way core's transports already spell it (`transport_can::dropped_rx()`).
  It counts the two refusals that were previously logs-only (#953): a message that does
  not fit `rx_bytes`, and a stray WebSocket CONTINUATION arriving with no message open.
  A frame lost to a connection drop is not counted — that is the link going down, not
  the receive path refusing a message.

### Changed

- **BREAKING: `esp_ws_client_link_t`'s handshake headers moved into the constructor and
  `set_handshake_headers()` is gone** (#959). The setter could not work: the constructor
  spawns the recv thread, the recv thread dials at once, and the setter necessarily ran
  after both. So the *only* ordering the API permitted was the racy one — a `std::string`
  assigned by the wiring task while `connect_once()` read it with `.empty()`/`.c_str()`,
  where a reallocating assignment can hand `esp_transport_ws_set_config` a `cfg.headers`
  that is already freed. Nothing in the API decided which side of that race won, so
  whether the FIRST dial carried the token was **undefined** — and a dial without one is
  refused by a peer whose graph WS gates admission, costing a 1.5 s reconnect backoff
  before the next dial. That is what made first-dial liveness nondeterministic by
  construction. Which side wins in practice is a scheduler property, not an API one: it
  was never measured on chip, and on the host fake a rebuilt pre-fix ordering had the write
  win **20 of 20** measured runs. That reconstruction assigns inside the constructor
  immediately after the thread spawn — a *narrower* write-to-read window than the setter it
  stands in for — so the rate is the arrangement most favourable to the write winning, on
  one host and one scheduler. It says the write won the runs that were made; it does not say
  the opposite interleaving cannot occur. A tokenless first dial is therefore what the old
  surface *permitted*; it is not a behaviour recorded here as observed.

  The headers are now the **fourth** constructor parameter (after `ws_path`, completing
  the "what the handshake requests" group) and the member is `const`: written before the
  thread that reads it exists, re-read on every re-dial, no lock and no snapshot. Empty
  still leaves `cfg.headers` NULL, so a dial without a token is byte-for-byte the
  historical request. Placing it fourth rather than last is deliberate — appending it
  would have forced any caller wanting a token to restate `rx_bytes`/`tx_bytes`/
  `recv_stack` positionally, pinning today's defaults into call sites that never meant to
  choose them.

  **What breaks:** `link.set_handshake_headers(tok)` after construction no longer compiles;
  move `tok` into the construction site. A call that passed buffer sizes positionally
  (`{host, port, "/ws", 4096, 4096, 12288}`) also no longer compiles — `std::string` is not
  constructible from `std::size_t`, so a size in the fourth slot is a hard error.
  **One exception, and it is silent:** a literal `0` in that slot is a null-pointer
  constant, binds to `std::string(const char*)` and yields `std::string(nullptr)`, which is
  UB at run time — `L(host, 8080, "/ws", 0, 0, 0)` compiles clean under
  `g++ -std=c++20 -Wall -Wextra`. Grep call sites for a literal `0` in the old `rx_bytes`
  position before trusting the compiler here.
  `libtracer_esp/esp_ws_client_link.hpp` is the only file involved.

  This is deliberately NOT a `start()` split. Deferring the recv thread would make the
  whole "set X before the first dial" family expressible, but its other motivation (#900's
  discarded `recv_stack`) was already answered by honouring the knob at spawn time, and
  the shape of a deferral on this link — which dials, re-dials and delivers on one thread —
  is the open contract question in #1102, not something to settle as a side effect here.

- **`esp_ws_client_link_t` now LOGS an outbound frame that exceeds `tx_bytes`**, with both
  sizes, alongside the `tx_drops` bump that landed with #942 (#959). `transport_t::send`
  returns void, so the router cannot be told the frame died; `tx_drops` says one did, but
  `send()`'s peer-down and short-write arms bump that same counter, so a bump does not even
  say which drop happened, let alone which knob was too small. A per-frame ceiling nobody
  can see is how a blob-carrying value or a composed reply vanishes with clean logs on both
  ends. The log is the new channel and the only one that names a size; the counter is
  unchanged. The 2048-byte defaults are unchanged — they are documented as modest on
  purpose and raising them costs RAM on every dialed peer; what was wrong was the silence
  around exceeding them, not the number.

- **BREAKING (chip targets): the portable `ws` transport is no longer built, and no `ws`
  entry is registered in the built-in transport catalog.** ESP-IDF WebSocket must never
  use POSIX sockets (#947 ruling). Core's `transport_ws_server` / `transport_ws_client`
  are the HOST implementation; on lwIP they are not merely unreachable but *unusable* —
  their scatter-gather egress asks `sendmsg` for `MSG_NOSIGNAL`, `lwip_sendmsg` rejects
  any flag outside `MSG_DONTWAIT|MSG_MORE` with `EOPNOTSUPP`, and `write_all_iov` reads
  that as peer-gone, so every data frame is silently discarded while the opening
  handshake and PING/PONG still answer (#948). They are therefore **absent**, not fixed.
  The sanctioned plane is the IDF-native links this component already ships:
  `httpd_ws_link_t` (on `esp_http_server`, needs `CONFIG_HTTPD_WS_SUPPORT=y`) and
  `esp_ws_client_link_t` (on `esp_transport_ws`), both bound by the application through
  `transport_vertex_t::provide_link`.

  Selection is by **which TU compiles**, not a feature macro — the rule
  `socketcan_link.cpp` vs. `socketcan_link_stub.cpp` already follows. The `linux` (POSIX
  host) target is unchanged and keeps the portable pair; it has glibc's `sendmsg` and no
  `esp_http_server`.

  **What breaks:** a `:children[]` SPEC carrying `kind=ws` with no staged link now
  answers `SCHEMA_NOT_FOUND` on a chip target instead of constructing a portable
  socket server that could not deliver anyway. Nodes already staging an IDF-native link
  with `provide_link` are unaffected. `CONFIG_LIBTRACER_TRANSPORT_WS` keeps its meaning
  ("build the WebSocket plane") — only *which* plane it builds is now target-decided.

  Measured on `examples/full_node`, esp32c6, `-Os`, ESP-IDF v6.0-dev: `nm` on the linked
  ELF went from **46** `transport_ws_server`/`transport_ws_client` symbols to **0**, and
  flash fell 394,146 → 381,098 B (**−13,048 B**; `libtracer.a` −12,769 B, image `.bin`
  −13,040 B). Flash here is tracked, never gated. `tools/check_esp_ws_plane.py` is the
  standing gate.

- **`examples/full_node` now sets `CONFIG_HTTPD_WS_SUPPORT=y`,** so `httpd_ws_link.cpp`
  — the sanctioned chip WebSocket *server* — is compiled by CI. It previously had no
  compile coverage anywhere: the config it is gated on defaults to `n`, and the portable
  server it replaces was silently filling in.

### Fixed

- **A chip build can no longer instantiate the spinlock pool (#1158, #963.3).** The component
  compiles `cpp/core/src/mem_pool.cpp` into every image, which exports `tr::mem::sync_pool_t` —
  the shorter, more discoverable name, documented by core as *"the multi-core-host spelling"*
  — while the correct type for a chip lives in a separate header whose own doc concedes it is
  opt-in. Nothing failed the build, so reaching for the wrong one compiled cleanly, passed a
  smoke test, and surfaced only as a `task_wdt` wedge under load with a particular priority
  ordering.

  The component now derives core's new `LIBTRACER_SPIN_WAIT_SAFE` from `IDF_TARGET` into the
  generated `config.hpp` — **`false` on every chip target**, `true` on `linux` — and core's
  guard turns the mistake into a compile error naming `tr::esp::critical_pool_t`. Read from
  `IDF_TARGET` rather than a `CONFIG_*` symbol deliberately: `CONFIG_*` is undefined in IDF's
  early requirement-expansion pass, so a Kconfig-derived value would render one way there and
  another in the build pass.

  `false` on **every** chip, not only the single-core ones: the hazard is priority-preemptive
  scheduling, not core count, so an SMP chip whose spinner and holder happen to share a core
  wedges exactly as a C6 does — which is also why `portmux_sync_t` takes the portMUX spinlock
  in addition to disabling interrupts.

  No footprint change: `libtracer.a` is byte-identical, and `full_node` + `inprocess_mirror`
  build unchanged for esp32c6 with the guard armed.

- **Public headers now propagate their ESP-IDF dependencies (#963.4).** `esp_http_server`,
  `tcp_transport` and `esp_driver_twai` moved from `PRIV_REQUIRES` to **`REQUIRES`**. Those
  three are named by headers under `include/libtracer_esp/` (`httpd_ws_link.hpp:#include "esp_http_server.h"`,
  `esp_ws_client_link.hpp:#include "esp_transport.h"`, `twai_link.hpp:#include "esp_twai.h"`), and `PRIV_REQUIRES` does not
  propagate include dirs — so a dependent that included one of ours without independently
  requiring the base component died with `esp_http_server.h: No such file or directory` and
  no hint that libtracer was the cause. `lwip` and `esp_driver_gpio` stay private: they are
  named only from `.cpp`. The CMakeLists' prose claim that libtracer's public headers expose
  no IDF types was true of `cpp/core/` and false of `libtracer_esp/`; it is now scoped.

- **`CONFIG_LIBTRACER_TRANSPORT_WS` now delivers the WS server link it advertises (#963.5).**
  The option's help promised `httpd_ws_link_t`, but the TU was gated on
  `CONFIG_HTTPD_WS_SUPPORT`, which defaults **n** in ESP-IDF and which the Kconfig neither
  selected nor mentioned. A stock project taking the default got the WS *client* link, no
  server link, and a bare `undefined reference to httpd_ws_link_t::httpd_ws_link_t(...)` at
  link time naming no cause — the public header stays includable either way, so nothing
  failed earlier. Kconfig now `select`s `HTTPD_WS_SUPPORT`, and the CMake gate emits a
  `message(WARNING)` naming the symbol when an existing sdkconfig pins it off.

- **`handle_` and `gate_` are atomic — the TX path no longer races the destructor
  (#963.2).** `claim_tx_slot`'s teardown gate documents the TX path as safe to run past the
  destructor, but `queue_send` read two **plain** members the destructor concurrently
  writes: a data race and UB by the memory model on every build. Both are now
  `std::atomic`, loaded **once** each into a local at the top of `queue_send` (they were
  read up to three times per send, so one send could act on two different values of the
  same member). Every other cross-thread member in the class was already atomic; these two
  had simply not been made to match.

  **This closes the UB, not the lifetime window.** A producer can still load a handle the
  destructor is about to `httpd_stop`, or a gate it is about to `delete`. What bounds that
  is the gate's existing `depth`/`cv` barrier, not the atomicity — and making these atomic
  is the precondition for reasoning about that barrier at all.

- **A condemned session leaves the bus facet immediately (#963.1).** `enumerate_peers` and
  `peer_link` filtered on `open` alone and ignored `dead`, while *every* sending path
  already refused a dead slot. Through the condemn→reap gap the link therefore answered
  "this peer exists" and "this peer is unreachable" at the same instant, and `peer_link`
  handed out an endpoint that was a guaranteed no-op. Both readers now also require
  `!dead`: the facet reports **reachability**, not table occupancy.

  **Behaviour change:** `peer_link` returns `nullptr` for a condemned-but-unreaped peer
  where it previously returned a live pointer that silently discarded every frame.

  **Cost, measured** (`-Os`): `httpd_ws_link.cpp.o` `.text` **13631 → 13833 B (+202,
  +1.5%)**, A/A null exactly 0 (byte-identical rebuilds). The per-frame paths are
  **unchanged** — `queue_send` and `tx_work` are byte-for-byte identical, because a relaxed
  atomic load of a pointer is a plain load. `peer_link` +9 B, `on_data_frame` +8 B; the
  destructor takes +417 B, which is teardown-only.

- **The derived WS send bound now accounts for IDF's two writes per frame, and can no
  longer derive to "block forever" (#956).** Two further corrections to
  `derive_send_timeout_ms`, on top of the strike cap (#840):
  - `SO_SNDTIMEO` is a **per-`send` property**, and `httpd_ws_send_frame_async` writes a
    frame as a header call plus a payload call (`esp_http_server/src/httpd_ws.c:447,455`),
    so one frame to one stalled peer parked the httpd task for **twice** what the
    derivation claimed. `kIdfWsWriteLegs` is now the third divisor.
  - The division had **no floor**: a large-but-legal `max_peers` truncated it to `0`, and
    `SO_SNDTIMEO = 0` means *block forever* — exactly the failure the derivation exists to
    remove. Clamped so no configuration can reach "unbounded" by arithmetic.

  **Behaviour change:** the default derived bound is now **208 ms** at the default cap of 4
  (was 416 ms after #840, 1250 ms before it). A peer that cannot absorb a frame inside the
  tighter bound accrues a strike sooner; a healthy peer is unaffected, since any completing
  send resets the streak. An embedder that wants the old latitude should pass an explicit
  `send_timeout_ms`.

  Also **logged, not fixed**: on an *adopted* server `max_peers = 0` means "unbounded" to
  admission but "assume 4" to this derivation, and `esp_http_server` exposes no reader for
  the real `max_open_sockets` — so the mismatch cannot be detected, only declared. The
  constructor now warns once. Whether `0` should remain legal in adopted mode is an API
  question this does not decide.

- **A post-101 refusal now spends the reconnect backoff instead of spinning (#1128).**
  `esp_ws_client_link_t`'s backoff was gated on `connect_once()` returning false, but an
  admission refusal can only be expressed *after* `101 Switching Protocols` is on the wire —
  so `esp_transport_connect` succeeds and the refusal looked like a connection that later
  dropped, not a failed dial. The loop re-dialed with **no delay at all**, re-allocating a
  transport pair every cycle; on a single-core target that starved the idle task, tripped the
  task watchdog, and the board panic-rebooted — resuming the dial on the next boot, so one
  misconfiguration could sustain a reboot loop. A connection that goes down having never had
  an inbound message delivered is now treated as a failed attempt and pays the same
  `kReconnectBackoffMs` a failed dial does. **Inbound is the test** — a send into a socket the
  peer has already decided to close still succeeds locally, so only a message *arriving*
  proves the peer admitted the session. A link that has exchanged traffic still retries a
  genuine drop immediately: the backoff is conditional, not blanket.

- **The derived WS send bound now divides by the strike cap as well as the peer cap
  (#840).** `derive_send_timeout_ms` computed `CONFIG_ESP_TASK_WDT_TIMEOUT_S / peers`, which
  makes ONE fan-out round of fully stalled peers fill the entire watchdog window. But a peer
  is not condemned on its first failed send — the brokenness detector wants
  `kMaxConsecutiveTxDrops` consecutive failures and each one costs a full bound — so the
  worst-case stall before the link is rid of a stalled peer set was `strikes` whole windows,
  not one. Downstream HIL measured 4959 ms of a 5000 ms budget consumed (99%), i.e. whether
  the board panics decided by noise. The bound is now
  `watchdog / (peers * kMaxConsecutiveTxDrops)` — 416 ms at the default cap of 4, was
  1250 ms. (#956 above then added IDF's two write legs as a third divisor, taking the
  shipped value to 208 ms; 416 ms was never released on its own.) **Behaviour change:** a
  peer that cannot absorb a frame within the tighter bound
  accrues a strike sooner, so a genuinely stalled session is torn down faster; a healthy one
  is unaffected, since any completing send resets the streak.

- **`httpd_ws_link_t::set_admission_cb`'s predicate now runs where the opening GET actually
  arrives — the server's WebSocket PRE-handshake callback — and its refusal stops the
  upgrade (#958).** `esp_http_server` answers the WebSocket handshake internally and returns
  from `httpd_uri()` *before* calling `uri->handler`, so a predicate consulted from the URI
  handler was never handed the opening GET at all: the handler is entered only for data
  frames, on an already-upgraded socket, and the peer is claimed there. The link now
  registers a `ws_pre_handshake_cb` thunk at **both** construction sites (own-server and
  adopted-server) which is called with the parsed opening GET — method, URI and every header
  readable through the ordinary `httpd_req_get_*` accessors — before the 101 is written and
  before the session latches the WS route. Returning `false` refuses the peer: no 101, no
  session, no slot, no per-socket policy, no entry in `enumerate_peers`. Unset (still the
  default) admits every peer, so an unconfigured link is unchanged. In adopted mode the
  predicate is scoped to this link's WS URI — registration is per-URI, so the rest of the
  caller's HTTP surface is untouched.

  **Consumer-visible consequences.** (1) The component's `Kconfig` now
  `select`s `HTTPD_WS_PRE_HANDSHAKE_CB_SUPPORT` when `CONFIG_HTTPD_WS_SUPPORT` is on — that
  is where the `httpd_uri_t` member lives, and it is present at this component's ESP-IDF
  floor (`>=5.5.5`), so there is no fallback tier and no second code path. (2) The
  predicate's `httpd_req_t*` is now a *handshake* request rather than a data-frame one,
  which is what makes header inspection meaningful; a hook that read nothing off it is
  unaffected. (3) A predicate is consulted once per CONNECTION, at the handshake, instead of
  once per opening-GET dispatch that never happened.

- **Documentation erratum, shipped in the same change (#958).** The header's threading
  section claimed "the WS URI handler is invoked once at the opening handshake (HTTP GET)
  and again for each subsequent data frame", and `set_admission_cb` / the `max_peers`
  parameter documented a refusal "at the top of every opening handshake". Neither described
  the code: the handler is never invoked for the opening GET, and both the admission
  predicate and the `max_peers` cap were reached only on a peer's FIRST DATA FRAME. The
  admission half is now true because the code moved; the `max_peers` text is corrected to
  say where that check really happens (first frame — this change does not move it). The
  0.7.1 `set_admission_cb` entry below is left as the historical record and is superseded
  by this one.

- **The dead opening-GET handler path is deleted (#958).** `on_handshake` — a second peer
  claim site, a second `max_peers` check and a second `bound_socket` call — was unreachable
  for a real WebSocket peer at the component's ESP-IDF floor, and reachable only by a plain
  non-upgrade GET on the WS URI, which it answered by claiming a peer slot for a socket that
  was not a WebSocket. Such a request now falls through to the frame path, where
  `httpd_ws_recv_frame` answers `ESP_ERR_INVALID_STATE` on a socket with no handshake done
  and the server closes it. `on_data_frame` is now the ONE claim site.

- **A FLAT `httpd_ws_link_t` no longer reports the WHOLE LINK down when one of its several
  sessions closes (#889).** `notify_departed` forked on the constructed mode correctly —
  peer-named evicts just the departed peer — but the FLAT arm fired
  `transport_t::notify_down` on **every** session close, and that hook is
  `fwd_router_t::link_down`: it drops every subscriber edge and label binding registered
  under the link's one NAME. Both defaults that make this reachable are the defaults
  (`peer_named = false`, `max_peers = 0` unbounded), so a two-tab deployment that never
  asked for the bus facet had one tab's hangup evict the other tab's subscriptions. The
  flat arm now waits for the LAST open session to depart (`any_open_session()`); a mid-life
  close notifies nothing and the survivors keep routing. This is the same rule
  `slot_server_t::teardown_slot` gained in core, in the one link that cannot inherit it —
  the issue named only the core servers, so this instance would otherwise have shipped
  unfixed.

- **`httpd_ws_link_t` closes a session whose frame was announced on the wire and then cut
  off, instead of dropping it as a recoverable frame** (#951). `esp_http_server` writes one
  WebSocket frame as TWO calls to the session's send function — the header, then the
  payload — and reports either failure as the same `ESP_FAIL`, so the link could not tell a
  frame that never started from one truncated after its header had gone out. It treated
  both as the #481 whole-frame loss: drop the frame, keep the socket. For the second that
  is unsound. The peer holds a header promising bytes that never arrive and consumes every
  later frame as this one's missing payload, so delivery stops on a socket both ends still
  consider open, and the very next small frame that succeeds resets the failure streak, so
  no teardown ever follows. The send override now brackets each frame and judges the FRAME:
  a failed write with bytes of that frame already on the wire is a stream desynchronisation
  and closes the session at once (the short-write response), while a failure with nothing
  written stays the droppable case it was. Behaviour change for consumers: such a peer now
  gets a close — and therefore an `onclose` and a reconnect — where it previously went
  silent. The desync log line names its cause (`short write` / `frame truncated`) and the
  bytes on each side, and no longer shares wording with the benign drop.

- **A receive-only graph peer is no longer the preferential LRU purge victim on an adopted
  server** (#955). Apart from the explicit `httpd_sess_update_lru_counter` API, ESP-IDF
  advances a session's LRU counter from inbound request processing only
  (`httpd_sess_process`); a server-initiated push does not touch it. So on a host that
  runs with `lru_purge_enable = true`, a peer that subscribes and thereafter only RECEIVES
  ages toward the lowest counter no matter how much this link is pushing to it — and
  `httpd_accept_conn`'s victim search (which skips only `for_async_req` sessions, never a
  WebSocket one) picks exactly that peer once the socket table fills. The eviction is
  well-formed, which is why it was invisible: it reached this link as an ordinary peer
  departure, indistinguishable from a hang-up. In adopted mode the link now calls
  `httpd_sess_update_lru_counter` after each successful send.

  Not immunity, and must not be read as any: at the host's socket ceiling some session is
  still closed. What changes is that the peer this link is actively serving stops being the
  one chosen first. Owning mode does not make the call — it sets `lru_purge_enable = false`
  on the config it starts the server with, so there is no purge to defend against and no
  session-table scan to pay for.

- **A too-small httpd task stack is now NAMED once instead of arriving as an unexplained
  reboot** (#955). At each session claim (once per connection, beside the socket options
  admission already applies) the link samples `uxTaskGetStackHighWaterMark` and logs one
  `ESP_LOGE` if the free headroom has fallen below the margin `kRequiredHttpdStack` buys
  over the 8 KB the same measurement found overflowing. It cannot prevent the overflow —
  the mark it reads is already a historical minimum — and it does not verify the
  precondition above; it converts a stack-protection panic on the batch-apply path from an
  unrelated-looking flake into a stated cause. The link stops sampling once it has
  reported.

- **Both WS links now detect a peer that vanishes without a FIN, and the client link
  reports its departure** (#957). Two halves of one gap.
  (1) **Detection, both links.** Nothing in either link noticed a peer that stopped
  existing — a Wi-Fi drop, a power cut, a killed browser tab, a NAT rebind. On the server
  the ways a session can end are peer CLOSE/FIN, a handler failure, the TX failure streak,
  the short-write condemn and `httpd_stop`, with no timer among them, and
  `lru_purge_enable = false` (the admission contract that forbids evicting a live peer)
  removes the one reclaim `esp_http_server` has for an idle socket — so such a peer held
  its slot and one unit of `max_peers` for the life of the process. On the client, a poll
  turn that times out is normal and there was no idle deadline, so `ok()` answered `true`
  for a dead peer indefinitely on an idle link. Both links now apply `SO_KEEPALIVE` plus
  the idle/interval/count tunables to the socket — `httpd_ws_link_t::bound_socket` at
  admission, `esp_ws_client_link_t` on every dial — using the values ESP-IDF documents as
  the defaults for `esp_http_server`'s own keepalive, so both ends of a board-to-board
  connection declare a peer dead at the same age. The server link applies them itself
  rather than relying on an adopted server's `keep_alive_enable`, for the same reason it
  applies its own send bound. Best-effort, and only behind the enable: a stack that
  refuses `SO_KEEPALIVE` keeps the previous behaviour for that one peer rather than half a
  policy. **Behaviour change:** a vanished peer's session is now failed by the stack and
  reclaimed (server) or dropped and re-dialed (client), on the order of tens of seconds
  instead of never.
  (2) **Reporting, client link.** `esp_ws_client_link_t` called `notify_down()` from
  nowhere: peer CLOSE, a read error, a poll error and a failed or short write were all
  silent, so the one departure seam a point-to-point link has
  (`transport_t::set_down_notifier`, which `fwd_router_t::add_child` wires to the eviction
  of that child's subscriber edges and label bindings) never fired, and the header's claim
  that this type substitutes for core's `transport_ws_client` "with no other change" was
  false on exactly that seam. The recv loop's not-connected arm — which is downstream of
  every one of those paths — now fires it once per connection that was up, with no
  transport lock held, before it re-dials; a LOCAL teardown still reports nothing, on
  core's `stop_` rule. **Behaviour change:** a reconnect is now a NEW session to the
  routing plane. The old premise (keep the edges so deliveries resume transparently) holds
  only for a blip the far side also survives, and the link cannot tell one from a peer
  that rebooted and forgot every subscription and label it ever issued — which left this
  node producing into a session that no longer existed and resolving compact labels
  against a stranger's label space. Re-establishing after a flap costs edge churn; that is
  the accepted trade.

- **`esp_ws_client_link_t` got a bounded-blocking discipline: a derived write bound, an
  interruptible backoff, and a teardown barrier** (#952). Three defects on one seam —
  `write_m_` and `stop_` were treated as if the operations under them were prompt.
  (1) `send()` held `write_m_` across a 4000 ms write timeout that IDF's `_ws_write`
  spends up to three times over (poll, header, payload), so a peer with a closed TCP
  window parked the *calling* task for up to 12 s against a typical 5 s task watchdog —
  a panic, not a dropped frame — and blocked the recv thread, which serializes its reads
  on the same mutex, from even seeing the CLOSE. Both blocking bounds are now derived
  from `CONFIG_ESP_TASK_WDT_TIMEOUT_S` the way the server sibling's send bound already
  is (#835): a dial gets half a watchdog window and one whole `send()` a quarter of one,
  and `SO_SNDTIMEO` is set on the socket next to the existing `TCP_NODELAY` so the
  blocking write leg is bounded too. **Behaviour change:** a peer that cannot accept a
  small frame within that budget now has its connection torn down and re-dialed instead
  of parking the sender; a dial that does not complete within half a watchdog window is
  retried rather than waited out. (2) The reconnect backoff was a plain `sleep_for`, so
  the destructor's join waited out the full 1.5 s of exactly the unreachable peer a
  re-dial exists for; it is now a condition-variable wait the destructor signals.
  (3) The destructor destroyed the transport handles with `write_m_` held nowhere, on
  the premise that the joined recv thread was the only handle user — which this type's
  own contract contradicts (`send()` may be called from any task), so a sender queued
  behind a stalled write woke up owning a destroyed handle. Teardown now disarms the
  link, destroys the handles under `write_m_`, and waits out every sender that had
  already *announced itself on the in-flight tally* — raised at the top of `send()`,
  before it queues on that mutex. That tally is the covered boundary, and it is the most
  a barrier inside the object can cover: a caller that has not reached it when the
  destructor reads it for the last time is not waited out, whether it is a `send()` that
  *starts* after the destructor returns or one that entered `send()` and is still short
  of the raise. Both stay the embedder's lifetime problem. A sender also reads the
  transport handle only behind the `connected_` acquire gate that pairs with the recv
  thread's release store: the re-dial rebuilds the handles holding no lock, so `write_m_`
  alone does not order that rewrite against a sender's read. No API change; a teardown
  that lands mid-dial still costs one dial bound, since `esp_transport_connect` takes no
  cancellation.

- **`httpd_ws_link_t::send` (the broadcast) no longer allocates, so a fan-out during a
  heap trough drops a frame instead of aborting the node** (#961). The fan-out opened by
  building a `std::vector` of destinations under `peers_m_` — the one container shape the
  rest of that translation unit is written to avoid, because under `-fno-exceptions` its
  throwing allocator turns a failed growth into `abort()` inside libstdc++'s `bad_alloc`
  stub. It sat AHEAD of every `new (std::nothrow)` fallback the TX path has, so the
  drop-on-OOM backpressure the header advertises was void on the one path every
  subscription push takes, and the failure was silent: no counter moves, no OOM log, just
  an unexplained reboot. The destinations are now snapshotted into a fixed on-stack chunk
  (`kFanoutChunk`, sized at the link's own `kDefaultPeerCap` socket budget) with the scan
  resuming where it stopped, so a broadcast to any number of peers takes no heap arm at
  all — there is nothing left to fail, hence no new drop counter and no sizing policy for
  the unbounded-`max_peers` case. A broadcast at or under the chunk still takes exactly
  one `peers_m_` hold; past it, one more uncontended acquisition per chunk. No API change;
  the header's steady-state allocation contract now covers fan-out explicitly.

- **`httpd_ws_link_t` fires the peer-departure eviction notifier with the handler gate
  RELEASED, not held across it** (#960). `reclaim_slot` scoped `peers_m_` to the field
  clears and fired the routing plane's eviction hook outside it — but its only caller held
  the handler gate's mutex for the whole call, so `fwd_router_t::link_down` (a walk of
  every subscribed vertex under the graph's own locks, bounded by nothing this link owns)
  ran under the one mutex every dispatch into the link takes and a destructor blocks on.
  `bus_link_t::notify_peer_down` documents the opposite precondition outright ("with none
  of its internal locks held"), and both core reference servers
  (`transport_ws_server::teardown_slot`, `transport_tcp_server::teardown_slot`) honour it;
  this link was the exception, and it established an undocumented `gate → router → graph`
  ordering edge that nothing recorded. `reclaim_slot` now returns the departed peer's name
  and `on_session_closed` fires the notification after the lock scope ends; the order it
  no longer has is written down on `gate_t`. What does **not** change is the lifetime
  guarantee holding the mutex supplied: the notification registers on the gate's existing
  `depth`/`cv` barrier — the same one a URI-handler frame uses — so `close_gate` still
  cannot return while one is in flight, and the notifier still cannot outlive the link.
  Scope, stated because both are easy to over-read into this: (1) the mutex-order edge is
  gone, so a thread holding a graph lock can always take the gate — but destroying a link
  while holding a lock its in-flight work needs still deadlocks on the barrier, exactly as
  it already did through the URI-handler join and as it does in `transport_ws_server`,
  whose destructor joins its poll thread for the same reason; (2) the eviction still runs
  synchronously on the httpd task from inside `free_ctx`, so a departing peer still costs
  that task the walk — moving it off is a separate design question (#1071). No API change.

- **`twai_link_t`'s TX backpressure window is spent PER FRAME again, and teardown no
  longer queues behind it** (#962). `write_raw` took `write_m_` and only then parked on
  the free-slot semaphore that *is* the FULL policy's backpressure point, so the window
  was per queue rather than per frame: on a controller whose tx-done never fires (a
  bus-off or stalled node), K concurrent writers spent `K * tx_timeout_ms` in series
  rather than one window each, and the destructor — which takes the same lock — inherited
  the whole series, so a link removal during a bus fault blocked the destroying task for
  the same multiple. `tx_dropped()` kept moving throughout, so the symptom read as "we're
  dropping, as designed" right up to the watchdog reboot. The semaphore is now taken
  OUTSIDE the lock, which leaves the lock covering only the submission (the node handle
  and the pool's serialized acquire); a writer parked across teardown re-checks the node
  under the lock and hands its token back rather than submitting to a deleted controller,
  and the destructor releases parked writers and waits for them to leave before deleting
  the semaphore they are waiting on. No API change.

- **`twai_link_config_t::tx_timeout_ms` is clamped to the task-watchdog period**
  (`CONFIG_ESP_TASK_WDT_TIMEOUT_S`, #962). It was taken verbatim, so a config could park
  a writing task longer than a task may go unfed and reboot the board instead of dropping
  the frame — the same class of footgun `derive_send_timeout_ms` exists for on the WS
  server link (#835). The bound is one FRAME's wait; a caller writing a burst on one task
  still sums its own frames' waits. Configs at or under the watchdog period — including
  the 20 ms default — are unaffected.

- **`httpd_ws_link_t`'s TX slot pool no longer dies four dropped datagrams into a boot**
  (#944). `httpd_queue_work` on the default non-blocking path is a bare `sendto` to a
  loopback UDP control socket, so an enqueue past the receiver's mbox is discarded inside
  lwIP while `sendto` — and therefore `httpd_queue_work` — still returns `ESP_OK`. The
  close path was routed around that fact with `shutdown`; the TX path still trusted the
  return value. A binned work item never ran, and the work item was the *only* thing that
  released the pool slot it had claimed: four of them and the pool was gone for the rest
  of the boot, after which every outbound frame took two global-heap allocations on a hot
  publish path. There was no counter for it — `enqueue_drops()` covers the *refused*
  enqueue, which already recycled correctly.

  A TX slot now carries a four-state lifetime (free / claimed / armed / running) instead
  of a single `busy` flag, and an exhausted claim sweeps the pool before giving up:
  a slot armed for longer than `kTxPoolSlots * send_timeout_ms()` — every other slot ahead
  of it, each stalled to this link's full per-socket send bound — is presumed lost and
  recycled. **Safety does not rest on that window.** A pooled work item lives inside its
  slot and so cannot carry an identity a re-claim would not overwrite; it is therefore a
  bare token meaning "send whatever slot *i* has armed", and a token that arrives after a
  reclaim either finds nothing armed or sends the later frame that is — correctly, since a
  payload and the destination it was gathered for are armed together. A window chosen too
  short costs a dropped frame (counted, and droppable by contract), never a torn one.
  Reclaiming happens only on the exhausted-claim path: no timer, no task, and nothing at
  all in the steady state. The **heap-fallback** work item (taken when the pool is
  exhausted) is *not* reclaimable by this or any timeout — the token holds a raw pointer
  to the shell, so freeing it on a guess is a use-after-free rather than a leak; what the
  fix removes is the driver that made those leaks unbounded, since a pool that cannot die
  is no longer permanently bypassed.

- **`httpd_ws_link_t`'s queued TX no longer delivers one peer's frames to another after a
  descriptor is reused** (#954, partial — the directed-resolve residue is #1013). The
  whole TX path identified its destination by bare fd: `send()`
  snapshotted fds under the peer lock and released it before enqueueing, the queued work
  item stored only `int fd`, and the drain asked `httpd_ws_get_fd_info(handle, fd)` —
  which reports "some websocket lives at this number", never "the session this frame was
  gathered for", because IDF's session lookup is purely fd-keyed with no generation. The
  residency window is wide: `httpd_server` handles ONE control message per `select()`
  pass while close, accept and handshake proceed in that same pass, so a peer can hang up
  and an unrelated client be accepted onto the recycled descriptor while the first peer's
  frames still sit in the queue. Those frames were then written to the new peer — a
  **cross-session data leak** on a peer-named server, where a directed FWD reply or a
  subscription push produced for one authenticated session was delivered to a different
  one — and their failures were charged to the newcomer's strike counter, closing a
  session that had failed nothing. The TX path now carries a `session_ref_t` (the peer
  slot plus a generation stamped at every claim) and re-validates it at each site through
  `live_fd`; a stale reference FAILS and the frame is dropped rather than misdelivered.

  **Scope: the enqueue → drain gap, not every gap.** The generation protects a reference
  from the moment it is MINTED. It does not protect the window BEFORE that: on the directed
  path a caller resolves a peer's endpoint via `peer_link` and sends later in the same
  forward hop, and `peer_endpoint_t::send` mints the reference from the slot's CURRENT
  generation — so whichever session occupies the slot at send time satisfies the downstream
  check. Under preemption that window is unbounded, and the misdelivery is still
  constructible. It is narrower than the window this closes and it predates this change,
  but it is the same consequence, so it is tracked as **#1013** rather than described as
  fixed. Closing it needs a per-resolution identity, which is an API-shape decision the
  shared per-slot endpoint object cannot absorb silently.

  Both halves of the shipped reference are needed: slots are recycled IN PLACE, so the departed peer's slot — and
  therefore the server's session ctx POINTER — is exactly what the next peer is handed,
  which is why the pointer comparison the teardown detach path uses does not close this
  hole on the live path. No public API change.

- **`esp_ws_client_link_t` now HONORS its `recv_stack` argument** (#900). The constructor
  accepted the knob and discarded it, spawning a plain `std::thread` — which on ESP-IDF
  takes the global `CONFIG_PTHREAD_TASK_STACK_SIZE_DEFAULT`, since a pthread's stack can
  only be set by arming `esp_pthread_set_cfg` for the next `pthread_create`. That thread
  runs in-call graph delivery through the `on_write` seam (the deep path the sibling
  *server* link sizes at 12288 bytes), so a caller who sized the stack for its delivery
  path silently got the default and a stack-overflow reboot. The save/set/spawn/restore
  recipe `twai_link_t` already carried is now one shared helper (`tr::esp::spawn_thread`,
  component-private) used by both links; the restore is what keeps the size from leaking
  onto later threads spawned by the same caller. `recv_stack = 0` still means "platform
  default" and arms nothing, so callers passing nothing are unchanged.

- **An over-sized inbound message is now dropped WHOLE** (#901). The receive loop reset
  its accumulator on overflow but kept reading the same message, so the remainder
  re-accumulated from offset zero and was handed to the router as a bogus standalone
  frame — the peer's stream desynchronised and nothing reported it. This never required
  fragmentation: `esp_transport_read` caps each read at the space offered and IDF
  re-reports the frame's `fin` on every one of them, so one over-sized *unfragmented*
  frame split across reads and its tail was delivered. The loop now tracks the current
  frame's unread bytes (from `esp_transport_ws_get_read_payload_len`), so "the message
  ended" is distinguishable from "the buffer ran out", and consumes the remainder of a
  dropped message without delivering it. Two adjacent gaps close with it: a stray
  CONTINUATION arriving with no message open is dropped (the rule `httpd_ws_link_t`
  already applies), and an **exact-fit** message — `off == rx_bytes` with `fin` — is
  delivered instead of being swept into the overflow branch.

### Changed — BREAKING

- **`httpd_ws_link_t` names accepted sessions `p<slot>`, not `<ip>:<port>`** (#994,
  ADR-0073 §2, #426). The old name could be ENUMERATED and never ADDRESSED:
  `graph::valid_segment` rejects both `.` and `:`, so a peer listed by the link's
  synthesized `:children[]` could not be spelled back in a `dst` path, and every FWD
  descent into one answered `INVALID_PATH (0x0021)`. That broke the enumerable⇒addressable
  invariant RFC-0020 §6 names as the precondition for its NAME-hop rejection — on every
  ESP-IDF node, while core's own bus servers had shipped `p<slot>` since #426.
  **Anything holding an `<ip>:<port>` peer name must re-resolve it**: `peer_link()`,
  `enumerate_peers()`, the departure seam and `peer_stats_t::name` all carry the slot name
  now. The physical address is not lost — it moved to the new
  `peer_stats_t::endpoint_str`, and the strike log prints both.

- **The component now requires ESP-IDF `>=5.5.5`** (`idf_component.yml`, was `>=5.3`) — a
  TX-path correctness floor, not a packaging preference (#949). Below it `httpd_queue_work`
  is a bare non-blocking `sendto` on `esp_http_server`'s loopback control socket, so an
  enqueue past `CONFIG_LWIP_UDP_RECVMBOX_SIZE` is discarded inside lwIP while the call
  still returns `ESP_OK`: the frame is lost with nothing observable anywhere, and the work
  item that would have released its TX pool slot never runs. From 5.5.5 the mbox slot is
  reserved through a counting semaphore before the `sendto` (`httpd_main.c`), so a full
  control queue is an `ESP_FAIL` the caller sees. **Consumers on 5.3.x, 5.4.x and
  5.5.0–5.5.4 are dropped**; a project on those versions must either upgrade or pin the
  previous component release.

- **`httpd_ws_link_t::tx_strands()` is REMOVED**, together with the machinery it reported
  on: the four-state TX slot lifetime, its age stamp, and the exhausted-claim sweep (#949).
  Above the new floor a slot cannot be pinned by an enqueue that silently never runs, so
  there is nothing to reclaim and nothing to count. `tx_slots_busy()` and
  `tx_slot_capacity()` stay. A consumer polling `tx_strands()` should drop the call;
  `enqueue_drops()` is now the whole TX-loss surface.

- **An exhausted TX slot pool drops the frame and counts it, instead of falling back to a
  heap work item** (#949, and #953's part B). The pool is the link's outstanding-send bound
  — `tx_slot_capacity()` sends in flight at once — and exceeding it increments
  `enqueue_drops()` and logs, on the same path a refused enqueue takes. The old arm posted
  an unbounded number of heap-allocated work items into a control mbox drained one message
  per server pass, which is a bounded and observable condition traded for an unbounded and
  invisible one; the exhaustion policy the record already rules is drop-and-count
  (ADR-0039 §4, ADR-0042 §2). **Consumer-visible consequence**: a broadcast to more peers
  than `tx_slot_capacity()` now delivers a pool's worth per pass and counts the rest as
  drops, where it previously heap-queued them. On a device the httpd task drains
  concurrently, so how much of a wide fan-out lands is a scheduling question — but it is no
  longer bounded by the heap, and every loss is on a counter. A host that fans out wider
  than the pool should read `enqueue_drops()`.

## [0.8.0] — 2026-08-06

### Changed

- No integration-layer changes — the component ships `core` 0.8.0, whose new
  `for_each_vertex` and subscription-observer APIs are thereby available to
  component consumers.

## [0.7.1] — 2026-08-04

### Added

- **`esp_ws_client_link_t::set_handshake_headers(std::string)`: append extra HTTP header
  lines to the opening-handshake request** (each `Name: value\r\n`-terminated,
  `esp_transport_ws` emits them verbatim; empty leaves the handshake byte-for-byte the
  historical one). The client counterpart to `httpd_ws_link_t::set_admission_cb`: a
  board-to-board dial carries no browser session cookie, so a token header here is how a
  dialing node authenticates itself to a peer whose graph WS gates admission. Applied on
  the next dial — set it once at wiring time before the link first connects.
- **`httpd_ws_link_t::set_admission_cb(admission_fn_t, void*)`: an optional predicate
  consulted at the top of every opening handshake, before the peer-cap check and any slot
  allocation.** Returning `false` refuses the peer cleanly (httpd closes the socket — the
  same path as the `max_peers` cap); a null hook (the default) admits every peer, so the
  historical open-graph behavior is unchanged. The seam a host uses to authenticate the
  graph WS the way it gates the rest of its HTTP surface — inspect the handshake request's
  headers (a session cookie, a shared token) and refuse an unauthenticated peer before it
  can read or write a single vertex. Read on the httpd task with no lock; set it once at
  wiring time before the link serves.

### Fixed

- **`httpd_ws_link_t` and `esp_ws_client_link_t`: `TCP_NODELAY` is now set on every
  WebSocket socket, removing the Nagle + delayed-ACK latency floor.** A libtracer WS frame
  is a small, self-contained TLV whose reply the peer is already awaiting — the request-reply
  shape Nagle stalls, adding tens of ms per round-trip with nothing to coalesce that the WS
  framing does not already batch. The server sets it per accepted socket at admission
  (`bound_socket`, alongside the #835 `SO_SNDTIMEO`), so REST sockets — which this link never
  upgrades — are untouched; the client sets it on the freshly connected `esp_transport` fd in
  `connect_once`. Both are best-effort: a peer whose socket refuses the option keeps the
  pre-patch latency for that one link rather than failing. Measured on an ESP32-C6 bench: WS
  request-reply RTT floor drops from ~52 ms toward the airtime bound (HIL-verified per the
  merge gate).

- **`httpd_ws_link_t`: WebSocket sends are now bounded by a derived per-socket send timeout,
  and the brokenness detector now aims at the peer that is actually broken (#835).** Two
  defects on one seam. (1) `esp_http_server` sets `SO_SNDTIMEO` on every accepted socket from
  `config.send_wait_timeout` (5 s by default) and every WS send runs on the single httpd
  task — the task that owns accept/recv for every socket the server has — so one peer with a
  full TCP window blocked that task for up to the whole timeout per frame, serialized under
  delivery fan-out, until the task watchdog fired and the HTTP plane stopped answering
  (observed on an ESP32-C6 under a delivery burst with a throttled browser tab subscribed).
  Every UPGRADED socket now gets a short `SO_SNDTIMEO` of its own at admission, DERIVED as
  the task-watchdog period divided by the peer cap — so one full fan-out round with every
  peer stalled still fits inside one watchdog window. The bound is a DERIVATION, not a
  measurement: the host tests prove the timeout is installed, the short-write handling and
  the strike attribution, while the starvation repro itself is silicon-only — that the task
  watchdog no longer trips is HIL-verified per the #835 merge gate. REST sockets are
  untouched: the server's `send_wait_timeout` still governs HTTP responses, so there is no
  config ripple.
  (2) The three-strikes teardown counted ENQUEUE drops and charged each to the fd of the
  frame that failed to enqueue. The control queue is shared, so when the stalled peer's slow
  sends jammed it the drops — and the session closes — landed on whichever HEALTHY peers
  sent next, while the stalled peer never accrued a strike. Failed SENDS now feed the
  per-session streak (they name their destination by construction) and refused enqueues feed
  a link-level counter and strike nobody. #481's protected behaviour is unchanged: one failed
  send still only drops that frame, and any successful send resets the streak, so the shipped
  "large reply times out between small frames" shape still never closes the session.
  (3) A close the link ASKS FOR is not a close that happens. `httpd_sess_trigger_close` is
  `httpd_queue_work(httpd_sess_close, …)` — the same loopback control socket, drained by the
  same single httpd task that is already serialized behind the stalled fd's queued sends — so
  it is strictly FIFO behind the very backlog it exists to clear, at a full send bound per
  entry; and on the default non-blocking path `httpd_queue_work` is a bare `sendto`, so an
  enqueue past that socket's small UDP mbox is dropped inside lwIP while still returning
  success. An `ESP_OK` from it is therefore no evidence a close was queued at all. The first
  on-silicon run of this fix measured the consequence exactly: the desync was detected and
  logged, and then the same fd kept failing every 2 s for a further two minutes with the peer
  never dropped — the starvation's period had shrunk, not the starvation. So the decision and
  the close are now separated. At the strike cap or on one short write the session is marked
  DEAD in the link's own state, under the existing peer-mutex discipline, at the instant of
  the verdict: `queue_send` then refuses new frames to that fd, `tx_work` skips frames already
  queued to it (the backlog drains at queue speed instead of a send bound apiece, which is
  what frees the httpd task), and the socket is `shutdown`, which needs nothing from the
  control queue — it takes effect on the calling line, makes every later write fail at once,
  and raises the readable-at-EOF event that gets the session reaped through httpd's own select
  arm. It never frees the descriptor, so `esp_http_server` keeps sole ownership of the fd's
  lifetime; the dead mark is cleared where the slot is recycled, on the httpd task, so it
  cannot outlive its session onto a reused descriptor number. `trigger_close` is still called
  as a best-effort second path, but nothing depends on its result. HIL-pending: that the
  stalled peer is now actually dropped and new WS connections stop timing out is a property
  of a real lwIP socket under a real fan-out and is re-verified on the bench, not claimed here.

- **`httpd_ws_link_t`: peers on IPv6 sockets were all named `0.0.0.0` (#835).** With
  `CONFIG_LWIP_IPV6` on — the default on this target — `esp_http_server` binds its listener
  `PF_INET6`, so every accepted WebSocket socket is `AF_INET6` and `getpeername` fills a
  `sockaddr_in6`. The peer namer decoded it as a `sockaddr_in`: the port read correctly (same
  offset) but the address read `sin6_flowinfo`, which is always zero. Every peer name on the
  bus tag, the census and — the case that mattered — the strike log was therefore
  `0.0.0.0:<port>`, so the one line that had to identify a stalled peer identified nothing.
  The family is now read from what `getpeername` actually returned, with v4-mapped addresses
  unwrapped so a dual-stack node keeps naming its IPv4 peers exactly as the census always has.

### Added

- **`httpd_ws_link_t` short-write guard.** Both constructors gained a trailing
  `send_timeout_ms` parameter (default `0` = derive, clamped to the server's
  `send_wait_timeout`) for hosts whose watchdog regime differs from the derivation's inputs,
  plus the accessors `send_timeout_ms()` and `enqueue_drops()`. Every admitted session also
  installs a send override (`httpd_sess_set_send_override`): lwIP returns the PARTIAL count
  when a bounded write expires mid-buffer, and `esp_http_server` treats any non-negative
  return as a delivered frame — which would report a half-written WebSocket frame as success
  and desynchronise the peer's framing for the life of the socket. A short write is now an
  error AND condemns that session immediately, bypassing the streak (a different fault class:
  the stream is broken, not a frame missing) — see (3) above for what "immediately" had to be
  made to mean, since the queued close it originally used could be delayed or silently lost.
  Existing call sites are source-compatible.

- **`httpd_ws_link_t` (adopted mode): the destructor now retires every session's close
  callback before the link dies (#816).** Each admitted peer is registered with
  `httpd_sess_set_ctx(handle, fd, slot, on_session_closed)`, so a link that adopted an
  external server used to leave that `free_ctx` pointing into freed memory: the next
  peer disconnect — or the adopting server's own `httpd_stop`, arbitrarily later — called
  it. The destructor now queues a self-contained detach onto the server's control queue
  (`httpd_queue_work`), which is the only context allowed to touch the session table, and
  clears each session's ctx/free_ctx there (`httpd_sess_set_ctx(.., nullptr, nullptr)` —
  which runs the outgoing callback inline, while the link is still alive) before closing
  the sessions; it returns only once that has happened. A destructor running ON the
  adopting server's own task detaches inline instead, because queued work there could
  only run after the destructor returns (the same self-deadlock #815 fixed for the TX
  pool). If the detach cannot run at all — the queue refuses it, or the server task is
  wedged past the teardown drain bound — the still-armed session slots are neutralised
  and LEAKED with a warning rather than freed under a live callback, so the late
  callback lands on valid, inert memory. No public API change; owning mode is unaffected
  (`httpd_stop` already closes every session synchronously). Teardown-only: on-device
  nodes leak the link by design, so the exposure was host/testbench teardown and any
  future dynamic-reconfiguration path.
- **`httpd_ws_link_t` (adopted mode): frames can no longer be dispatched into a
  destroyed link, and the destructor joins the handler before freeing anything (#816).**
  Unregistering the WS URI does not stop inbound frames: `esp_http_server` copies the
  route (`handler` + `user_ctx`) into each session as it answers the handshake
  (`httpd_uri.c`) and dispatches from there (`httpd_parse.c`), clearing it only when that
  session is deleted — which a link cannot force and, for a peer that upgraded without
  ever sending a frame, cannot even observe. The registered `user_ctx` is therefore now a
  small handler GATE rather than the link: after teardown the gate holds no link, so a
  late frame is refused (httpd closes that socket) and a late session callback is inert,
  and while a handler frame IS inside the link the destructor blocks until it leaves.
  The gate is deliberately leaked in adopted mode, since the set of sessions still
  routed at it is unknowable. Also fixed on the same seam: the session being serviced by
  an in-flight handler is now neutralised rather than detached (`httpd_sess_set_ctx`
  edits the request, not the socket table, for that one fd, and `httpd_req_cleanup` runs
  its callback after the destructor has returned); a completed reassembly is moved out of
  its slot before delivery, so an in-call teardown cannot be followed by a write into the
  freed slot; and the queued detach now identifies its sessions by stored context, not by
  socket descriptor alone, so an item draining late cannot run a co-tenant's `free_ctx`
  or force-close its session after the descriptor was recycled on the shared server.

## [0.7.0] — 2026-08-02

### Added

- **`tr::esp::critical_pool_t` — a thread-safe, slab-bounded `mem_backend_t` for a
  single-core ESP32 (#770).** `include/libtracer_esp/critical_pool.hpp`. `portmux_sync_t`
  implements core's `tr::mem::pool_sync_policy` with `portENTER_CRITICAL_SAFE` /
  `portEXIT_CRITICAL_SAFE`, and `critical_pool_t` is `tr::mem::synchronized_pool_t` specialised
  on it — the interrupt-disable variant
  [ADR-0060](../../../../docs/adr/0060-lkv-copy-store-injected-value-backend.md) §2 names for a
  priority-preemptive target, where core's spinlock `sync_pool_t` would let a high-priority task
  spin on a lock its lower-priority holder cannot release. `is_isr_safe` is `true` (the section
  disables interrupts, and the `_SAFE` macros pick the ISR-context primitive). Inject it wherever
  a shared byte seam must live in the application's own slab — `transport_vertex_t`'s
  `rx_backend`, `graph_t`'s `value_backend`, `fwd_router_t`'s `flat`; a bare `tr::mem::pool_t` is
  unsynchronised and wrong at all three. **Opt-in construction — nothing defaults to it**, and an
  app that never names it links nothing (the compile-gate TU `critical_pool.cpp` instantiates the
  specialisation on chip targets so the adapter is type-checked by every build; `--gc-sections`
  drops it). The bundled `full_node` example wires it behind its per-target platform seam.

- **`esp_ws_client_link_t` — an ESP-IDF `esp_transport_ws`-backed WebSocket *client*
  `transport_t` (dial-out).** The embedded-native counterpart to core's portable
  `transport_ws_client` and the dial mirror of `httpd_ws_link_t`: the RFC 6455 opening
  handshake, masking/framing, and PING/PONG/CLOSE control frames run inside ESP-IDF's
  tested `esp_transport_ws` (over core `tcp_transport`), instead of the raw-socket client's
  hand-rolled handshake that does not reliably complete on lwIP silicon. One inbound BINARY
  message is one libtracer TLV, read directly into a reusable buffer (server→client frames
  are unmasked, so RX is a zero-copy fill) and delivered borrowed in-call to the router;
  `send()` emits one masked BINARY frame, copied once into a reusable scratch (client
  masking is in-place, so a shared frame must not be mutated). Point-to-point: `bus()` is
  nullptr, `delivers_ropes()` is false. A single recv thread owns the read side and re-dials
  with backoff (a transient drop keeps subscriber edges, resuming on reconnect); all handle
  access is serialized by one syscall-brief mutex. Chip-only, gated on
  `CONFIG_LIBTRACER_TRANSPORT_WS` (default `y`); adds `tcp_transport` (core IDF) to the
  unconditional `PRIV_REQUIRES`. The portable `transport_ws_client` still compiles; a node
  that binds this link leaves it unreferenced for `--gc-sections` to drop, the same
  coexistence as `httpd_ws_link_t` vs the raw server.

- **`CONFIG_LIBTRACER_TRANSPORT_{UDP,TCP,WS,CAN}` — per-transport Kconfig knobs (#393).**
  The component now gates each built-in transport's translation units on its own
  menuconfig bool, mirroring the core CMake options `LIBTRACER_TRANSPORT_{UDP,TCP,WS,CAN}`.
  All four **default `y`**, so a stock node compiles the full transport set and
  `libtracer.a` is byte-identical to before. Turning one **off** sheds that transport's
  factory glue + socket TU(s) from the archive — e.g. UDP drops `builtin_transport_udp` +
  `transport_udp`; WS additionally drops the chip-native `httpd_ws_link_t`; CAN drops
  `transport_can` + the TWAI `twai_link_t` — and a `SPEC` of that trimmed `kind` then
  resolves to `SCHEMA_NOT_FOUND` (the factory is simply absent). This is the RAM-audit
  "compose the C6 for its role" lever (shed unused transports), with **no in-source
  feature macros**: selection is which TUs the build compiles, and the
  `register_builtin_transports` dispatcher is CMake-generated to call only the enabled
  factories (the hand-written full-node form is used when udp+tcp+ws are all on, so a
  stock build is unchanged). The transport `PRIV_REQUIRES` (`esp_driver_twai`,
  `esp_driver_gpio`, `esp_http_server`, `lwip`) stay **unconditional** — a Kconfig-gated
  REQUIRES never propagates in IDF's early requirement-expansion pass — and are free when
  their TU is absent (`--gc-sections` drops the link dep).

### Changed

- **`CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES` now rides the generated `libtracer/core/config.hpp`**
  ([ADR-0068](../../../../docs/adr/0068-build-configuration-is-plain-cpp-config-header.md))
  instead of a PUBLIC compile definition: the component `configure_file`s the header from the
  Kconfig value and lists it before `cpp/core/include`, so every dependent TU reads the same
  constexpr `tr::graph::kVertexLockStripes` — the ODR hazard the PUBLIC `-D` existed to manage
  is gone by construction. menuconfig behavior is unchanged.

- **`httpd_ws_link_t` steady-state RX/TX no longer allocates per frame (#814).** Two
  once-per-link buffers replace the per-frame heap on the hot paths, bringing the server
  link toward `esp_ws_client_link_t`'s allocation discipline. **RX:** a frame that fits the
  2 KB reusable scratch (all graph control TLVs) is read into it and delivered borrowed —
  the exact-size `new (std::nothrow)` remains only as the fallback for larger frames (up to
  the 32 KB abuse cap), trading one allocation for not pinning 32 KB permanently. **TX:** a
  send claims one of 4 pre-allocated work slots **lock-free** (a CAS scan; senders on any
  task, released by the httpd task as the send drains) and gathers the frame straight into
  the slot's ~1.5 KB inline payload — no allocation. A frame past the inline capacity keeps
  the pooled shell and takes a nothrow heap payload; a momentarily exhausted pool falls back
  to the previous fully-heap work item. Every fallback stays nothrow with the same
  drop-on-OOM backpressure (`note_tx_result` streak accounting unchanged) — never an abort.
  No API change; ~8.5 KB of heap moves from per-frame churn to one construction-time
  allocation per link.

## [0.6.0] — 2026-07-23

## [0.5.0] — 2026-07-21

### Added

- **`CONFIG_LIBTRACER_VERTEX_LOCK_STRIPES` — Kconfig knob for the vertex
  lock-stripe count.** libtracer's one process-global mutable buffer is the
  vertex lock-stripe table (`cpp/core/include/libtracer/core/vertex.hpp`, #361 §2): it
  costs N lazily-allocated FreeRTOS mutexes (~90 B of heap each) plus N
  condition variables once a `graph_t` exists, independent of how many vertices
  are registered. The core header already honored a
  `-DLIBTRACER_VERTEX_LOCK_STRIPES` override; this exposes it through
  menuconfig (default **16**, unchanged) and propagates it as a **PUBLIC**
  compile definition so every translation unit that includes
  `<libtracer/core/vertex.hpp>` agrees on the `inline constinit` table size (a
  mismatch would be an ODR violation). A single-core chip node can drop it
  (e.g. 4–8) to reclaim RAM; the lock-free LKV read/write hot path is
  unaffected — only control-plane lock contention (ring trim, edge/ACL
  mutation, `await` wake) rises. Doctrine-pure per RFC-0006 (bounds are
  per-target config, never a synthetic magic number).

### Changed

- **`httpd_ws_link_t` heap exhaustion no longer aborts the node (OOM soft-fail).**
  With `-fno-exceptions`, the throwing allocator turned heap exhaustion on the
  in-call WS service path into `abort()` (decoded on-device: 3/3 browser-session
  crashes on the httpd task while serving a ~12.7 KB composed-read reply). All
  buffers on that path are now nothrow with graceful degradation: (1) TX — the
  reply is gathered **once** from the caller's iovec into the queued work item
  via `new (std::nothrow)` (the link and its `peer_endpoint_t` now override
  `transport_t`'s iovec `send()`, eliminating the base default's throwing gather
  temporary and the frame's double-buffering); a gather-OOM lands in the existing
  `note_tx_result` drop/close ladder as a counted drop. (2) RX — the pass-2
  payload buffer is nothrow (OOM closes that session), and fragment reassembly
  moved to a nothrow exact-size regrow buffer (OOM drops the in-flight message,
  keeps the peer). No wire-visible change: peers observe the pre-existing
  drop/close backpressure behavior instead of a device reboot.

- **`httpd_ws_link_t` no longer goes silently deaf on a failed WebSocket send.**
  Previously the TX work callback ignored the `httpd_ws_send_frame_async` result,
  so a send failure (e.g. a large fragmented frame timing out the socket's 5 s
  `SO_SNDTIMEO`) left the session open while the peer silently missed frames.
  Now a failed send logs a warning and **triggers the session's close**
  (`httpd_sess_trigger_close`, flowing through the normal `free_ctx` teardown),
  so the client's `onclose` fires and it can reconnect into clean state.
  Likewise, TX enqueue drops (`httpd_queue_work` refused / work-item OOM) — which
  were silently discarded — are now logged and counted per session; a session
  accumulating `kMaxConsecutiveTxDrops` (3) consecutive drops with no successful
  enqueue in between is treated as broken and closed the same way. Clients that
  held a connection during TX failure will now observe a disconnect instead of a
  half-dead session.
