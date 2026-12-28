# libtracer (Rust binding)

Native Rust implementation of the libtracer wire codec. The crate is `libtracer`,
versioned in **lockstep** with the C++ core (one `vX.Y.Z` tag releases everything
at that version) and published to [crates.io](https://crates.io/crates/libtracer).

## Status

**Native wire codec implemented** ([#57](https://github.com/avatarsd-llc/libtracer/issues/57)).
A from-scratch `#![no_std]` (`alloc`-only, no external dependencies) implementation of
the protocol-v1 wire format — `decode` / `encode` plus the CRC-32C / CRC-16-CCITT
primitives. It is kept in lock-step with the C++ and TypeScript cores by the shared
conformance vectors and the cross-core CI gate; see the [CHANGELOG](CHANGELOG.md).
Higher-level graph/transport APIs are still to come.

## Strategy

The original plan (decision **Q2.3**) was a **two-crate FFI** layout: `libtracer-sys`
(raw `bindgen` bindings to the C++ core) plus a safe `libtracer` wrapper.

**This was superseded by [ADR-0028](../docs/adr/0028-native-cores-kept-consistent-by-conformance-vectors.md).**
Rust gets a **native, pure-Rust core** — not an FFI shim over C++ — kept in lock-step
with the C++ and TypeScript cores by the shared conformance vectors and the CI gate
(`conformance/run-all.py`). The published crate is `libtracer` (single crate; no
`-sys` crate, because there is no native library to link).

Rationale: a native core compiles to WASM and `no_std` targets without dragging a C++
toolchain through the FFI seam, and the conformance gate makes "three independent
implementations" cheaper to keep consistent than one impl behind two language wrappers.

## Use

```bash
cargo add libtracer
```

The crate's version is the release's: `libtracer` on crates.io carries the same `X.Y.Z` as the
C++ core's tag.

## Security posture

The crate is a wire codec: it decodes and encodes protocol-v1 frames and checks their CRCs, and
it opens no socket and authenticates nobody. Security lives in the C++ implementation, where it
is enforced: the Noise link authenticates and encrypts a hop, and the graph's ACL authorizes
each operation ([Noise link](../docs/concepts/security/noise-link.md),
[ACL](../docs/concepts/security/acl.md)). A Rust program that decodes frames from a network
trusts whatever delivered them, unless it reaches the network through such a link.

## Releasing

The crate publishes to crates.io automatically on a `vX.Y.Z` release tag, in
lockstep with the C++ core and the npm packages — see
[`.github/RELEASING.md`](../.github/RELEASING.md) and
[`release.yml`](../.github/workflows/release.yml). Needs the
`CARGO_REGISTRY_TOKEN` secret.
