# ESP-IDF: a request and its reply over Noise

A Noise link ([reference/23](../reference/23-noise-link-binding.md) as
[RFC-0038](../spec/rfcs/0038-identity-credential-and-noise-identity-patterns.md) amends it)
carries frames inside a Noise session over UDP between two devices, each proving its own static
key behind a fleet PSK. This example builds two links in one image, a DIAL link and a LISTEN link
talking over `127.0.0.1`, each with its own node key. The DIAL side holds no key for its peer at
first, so its first handshake is an XXpsk3 first contact; its verifier records the responder's
key, the application hands that key back to the link, and the next handshake is an IKpsk2
link-up. Each time it sends one request, which the LISTEN side echoes as the reply.

## What to notice

- **One Kconfig option turns it on.** `CONFIG_LIBTRACER_NOISE_CRYPTO_PSA=y` in `sdkconfig.defaults`
  makes the component define the PSA backend and selects the mbedTLS options ESP-IDF leaves off.
  The module is header-only, so an image without the option compiles none of it.
- **The application sizes mbedTLS's key-slot table.** `main/psa_slots.h` is passed as
  `MBEDTLS_USER_CONFIG_FILE` from the project `CMakeLists.txt`. The rule is one slot per node
  key, two per Noise link and two per handshake that may run at once, so these two links, their two
  node keys and the one handshake between them, whose two ends run at once, need 10, each 32 B.
  Without static slots the psa-crypto backend (`libtracer/platform/crypto.hpp`) refuses to build.
- **The library holds no key, no entropy, no clock and no peer store.** The host type gives it
  the key store (`psk`, which answers a `noise::psk_t` the application holds at a stable
  address: the PSK and its MAC key), the node key (`node_key`), the peer key for an IKpsk2 link-up
  (`peer_key`), the verifier policy and the link list (`verify`, `link_list`), the random source
  (`ephemeral`, PSA's, backed by the hardware RNG) and the initiator counter (`next_counter`, a
  `noise::boot_counter_t`). The clock reaches the links as the `now` passed to `sweep`.
- **The node key.** A device installs its `:identity` ed25519 key with
  `node_key_t::install_ed25519(seed, public_key)`, which puts it in X25519 form. The example has
  no ed25519 signer, so each end installs a bare X25519 key from PSA's random source.
- **The example policy is no access control.** Its `verify` accepts every key and names the peer
  by the key's first bytes. A real policy checks the credential and its own peer list; the
  library ships none, and a host without `verify` does not compile.
- **Revoke and held refused.** To show the link-up, the example ends the first session through
  `revoke` on its own link list, which holds the DIAL link refused until `release_refused()`.
- **lwIP serves `127.0.0.1` only with its loopback interface**, so `sdkconfig.defaults` sets
  `CONFIG_LWIP_NETIF_LOOPBACK=y`.
- **Board-only, named and not run:** to reach a host or a second board instead, give the DIAL link
  that peer's address and run a LISTEN link with the same PSK there, once the board has joined a
  network (Wi-Fi or Ethernet bring-up, which is the application's).

## What it costs on an ESP32-C6

Measured with ESP-IDF 6.0 (mbedTLS 4) and GCC 15.2 on an ESP32-C6 psa build, by a layout probe
(the compiler printing each size and offset of `delivery_bench`'s link type):

| | bytes |
| --- | --- |
| per link: the `noise_link_t` object, its UDP carrier's 208 B and the transport base included | 640 |
| per link: the block at rest from `memory.state` (one session, the remote static key, the subject), asserted `<= 112` at compile time | 112 |
| per handshake, while it runs: the handshake slot, before its stored messages | 440 |

Under NNpsk0 the same object was 640 B and the block 352 B (DIAL) or 296 B (LISTEN), so a link
at rest is 240 B (DIAL) or 184 B (LISTEN) smaller. The handshake times (XXpsk3 and IKpsk2, cycles
and microseconds, both verifier calls included) and each link's RAM at a handshake's peak, per
pattern and role, are the Noise arm of `examples/delivery_bench`. The flash figures the component
README gives for a
[trimmed mbedTLS](https://github.com/avatarsd-llc/libtracer/blob/main/cpp/platform/esp-idf/README.md#a-trimmed-mbedtls-for-a-noise-link)
were measured on this example before RFC-0038, when it ran NNpsk0.

## Source

```{literalinclude} /cpp/platform/esp-idf/examples/concepts/noise_link/main/app_main.cpp
:language: cpp
:linenos:
```

## Build and run

```console
$ cd cpp/platform/esp-idf/examples/concepts/noise_link
$ idf.py set-target esp32c6 build
$ idf.py flash monitor        # board-only
```

The same request over a WebSocket, with both ends in the image, is a second build of it:

```console
$ idf.py -B build/ws -D SDKCONFIG=build/ws/sdkconfig \
    -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.websocket" set-target esp32c6 build
```

CI builds both for `esp32c6`, and also builds and runs both on the ESP-IDF `linux` target, where the
links bind host ports. See also: [the Noise module](../modules/security-noise.md) ·
[one link, and its `max_frame`](esp-idf-one-link.md).
