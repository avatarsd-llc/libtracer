# PlatformIO integration

Packages the libtracer reference implementation as a PlatformIO library.

## Use

In your `platformio.ini`:

```ini
lib_deps =
    libtracer
```

Or pin to a git revision while pre-1.0:

```ini
lib_deps =
    https://github.com/avatarsd-llc/libtracer.git
```

## Conformance profile

**P1 — single-transport leaf** (the generic embedded profile). The concrete transport is
chosen per board (`transport_uart`, `transport_tcp`, `transport_can`, …); PlatformIO ships
the core + lets the project select its transport module. See the
[conformance profiles](../../../docs/reference/00-overview.md#conformance-profiles) and the
[module catalog](../../../docs/reference/10-module-catalog.md).

## Default modules

Required modules + one project-selected transport. No discovery/executor/security by
default — add them explicitly per deployment.

## Security posture

**Unsafe by default in v0.1** — no `security_*` modules exist yet (TLS/DTLS/PSK/ACL
enforcement are post-MVP). Run on a trusted link until the matching `security_*` module
for your transport lands.

## ESP32 CAN (TWAI)

On an `espressif32` target the build hook below also compiles the ESP-IDF TWAI
`can_link_t` and exposes its header, so `transport_can` gets a real on-chip CAN 2.0
bus. Construct a `tr::net::twai_link_t{{tx_gpio, rx_gpio, bitrate}}`, hand it to a
**CLASSIC** `transport_can` (TWAI is classic-only, no CAN-FD), and register
`can_transport_factory()`. On every other platform the hook is a no-op.

**CAN needs the bus tier, which is opt-in since v0.17.0**
([#1670](https://github.com/avatarsd-llc/libtracer/issues/1670)). Set it in `platformio.ini`;
the hook then compiles `transport_can.cpp` (and, on `espressif32`, `twai_link.cpp`) AND binds
`kBusLinks = true` in a generated `libtracer/config_override.hpp`, so the two halves cannot
disagree. The S5 liveness engine is the same shape:

```ini
[env:esp32c6]
custom_libtracer_bus_links = yes        ; CAN/TWAI, peer-named tcp listeners
custom_libtracer_self_heal_links = yes  ; self-healing udp/tcp DIAL connections
```

Both default to `no`. The generated fragment also binds `kListedWaitSources = true` on every
platform: the package always compiles the wait module's lwIP adapter (`wait_lwip.cpp`, never the
`epoll` one), which keeps its list link in each source and refuses to compile without it
(#2147); every socket link then waits on a wait module the application drives, as none runs a
thread of its own (#2148); and binds `kCxxExceptions` from the compiler's `__cpp_exceptions`, so a build without
C++ exceptions has `heap_source_t` draw from `malloc` / `aligned_alloc` / `free` (#3059). A
`libtracer/config_override.hpp` of your own still works: the generated one includes it instead
of binding its own, and `static_assert`s that it binds the two link modules the way these
options say, binds `kListedWaitSources = true`, and binds `kCxxExceptions = false` in a build
without exceptions.

This glue is gated at **compile + link** by the `pio-esp32-can` workflow, which packs
the package and `pio run`s the `framework = espidf` consumer in
[`cpp/tests/packaging/pio_esp32_can/`](../../tests/packaging/pio_esp32_can/). Moving frames
on a real bus is a separate, still-open sign-off — the job energises no pin.

## WebSocket on `espressif32`

**A PlatformIO `espressif32` build serves and dials WebSocket with core's pair**,
`ws_server_transport_t` and `ws_client_transport_t` (#2152 own WebSocket server on lwIP, #2816
one WebSocket dialer), registered as the built-in `ws_listen` and `ws_dial` kinds, as on every
other platform. Given the node's wait module neither owns a task, and lwIP's socket write takes
no flag it refuses (#3127, lwIP socket write).

## Files

- `library.json` (repo root) — PlatformIO manifest (points at `cpp/core/include/` and
  `cpp/core/src/`, and lists what `pio pkg publish` ships in `export.include`).
- `pio_esp32_can.py` — the `build.extraScript` hook described above. It also owns the
  package's **source filter** (a manifest `build.srcFilter` would take precedence over
  the script's and cannot express the per-environment `espressif32` WS exclusion).
- `libtracer_builtin_transports.py` — the generator the hook runs to write
  `register_builtin_transports` from core's one template, `cpp/links/common/src/builtin_transports.cpp.in`
  (#2439): udp, tcp and ws everywhere, udp and tcp on `espressif32`. The CMake builds
  generate theirs from the same template; `tools/check_builtin_transports.py` holds the two
  generators byte-identical.

## Releasing

`pio pkg publish` is run from CI on tag `v*` (see `.github/workflows/publish-pio.yml` once added).
