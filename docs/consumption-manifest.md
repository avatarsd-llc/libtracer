# Consumption manifest

Each libtracer release publishes a machine-readable **consumption manifest**: the library's
measured consumption for this release, as stack, flash, static RAM and RAM per object. Every
figure names the build it was measured in: the target, the toolchain, and the Kconfig or
compile-time policy. Budgets belong to the application. The manifest gives your CI what it
needs to compare a libtracer upgrade with your own budgets before the upgrade reaches a device.

- **Where:** the release's assets on GitHub (`consumption-manifest.json`), and the docs site
  at [consumption-manifest.json](https://avatarsd-llc.github.io/libtracer/consumption-manifest.json). The site's copy is the latest
  release's, rendered as tables on [the figures page](consumption-figures.md).
- **Schema:** [consumption-manifest.schema.json](https://avatarsd-llc.github.io/libtracer/consumption-manifest.schema.json)
  (JSON Schema 2020-12), `schema_version` 1.
- **Reproducible:** the tag workflow merges artifacts that the gates already produce on the
  tagged commit. `tools/consumption_manifest.py build` turns the same artifacts into the same
  file. It adds no measurement of its own.

The figures are measured consumption for this release, reported, not gated. Our own CI keeps
separate pins on several of them, as regression tripwires on our code; the manifest carries none
of those pins.

## What it holds

| Section | Each figure is | From |
| --- | --- | --- |
| `stack` | the worst static stack from a receive entry point, per delivery arm (`borrowed`: no `memory.rx`; `owning`: `memory.rx` set, the worst of a rope of several links and a single piece; `one-piece owning`: `memory.rx` set, the path a single-piece frame takes). Application handlers and platform frames are not counted. | `tools/esp_stack_gate.py` on the `transport_footprint` image |
| `flash` | text+rodata of the libtracer component, and of each transport's own objects, per image | `tools/esp_size_gate.py` on the `full_node` and `transport_footprint` images |
| `static_ram` | data+bss+iram of the libtracer component per image, with its bytes per memory type (`DIRAM`, ...) | `tools/esp_size_gate.py` |
| `object_ram` | library RAM per peer, per link at rest and per remote subscription; a few rows count blocks | the counted ledger, `cpp/bench/ledger/ram_per_peer.json` with `cpp/bench/ram_census_pins.json` |
| `node` | flash and static RAM (data+bss) of the required-modules node, linked on its own for a Cortex-M0 and for the ESP32-C6's RV32 core | `tools/cortexm0_footprint.py` and `tools/rv32_footprint.py` |

## Fields

Top level:

| Field | Type | Meaning |
| --- | --- | --- |
| `schema_version` | integer, `1` | Bumped when a field is removed or changes meaning. Adding a field does not bump it. |
| `library` | `"libtracer"` | |
| `release` | string | The release tag, for example `v0.24.0`. |
| `commit` | 40-hex string | The tagged commit. |
| `framing` | string | How to read the figures: measured consumption for this release. |
| `stack`, `flash`, `static_ram`, `object_ram`, `node` | arrays of figures | The five sections above. A manifest of an earlier release has no `node`. |

Every figure has these fields:

| Field | Type | Meaning |
| --- | --- | --- |
| `id` | string | Stable name of the figure, for example `full_node: libtracer component`. Budget by this. |
| `value` | integer ≥ 0 | The measured figure. |
| `unit` | `"bytes"` or `"blocks"` | `blocks` only for the per-subscription block counts in `object_ram`. |
| `config` | object | The build the figure was measured in (below). |
| `measure` | string | `stack`, `flash`, `static_ram`, `node`: what the number counts and what it leaves out. |
| `entry_point`, `arm` | string | `stack` only: the function whose task the path runs on, and the delivery arm. |
| `scope` | string | `flash`, `static_ram`: `"component"` or `"transport"`, the whole component or one transport's objects. `node`: `"flash"` or `"static_ram"`. |
| `by_memory_type` | object of integers | `static_ram` only: the component's bytes per esp-idf-size memory type. |
| `method` | `"measured"` or `"static"` | `object_ram` only: measured by the host census, or a static count read from the code. |
| `basis` | string | `object_ram`, static counts: the reading that produced the number. |

`config` for an image figure (`stack`, `flash`, `static_ram`):

| Field | Meaning |
| --- | --- |
| `target` | The chip target, for example `esp32c6`. |
| `toolchain` | The compiler's `--version` first line. |
| `image` | The example under `cpp/integrations/esp-idf/examples/` the figure was measured on. |
| `sdkconfig_defaults` | That image's `sdkconfig.defaults` path at the tagged commit. |
| `kconfig` | Its `CONFIG_*` settings, as strings. |

`config` for a `node` figure:

| Field | Meaning |
| --- | --- |
| `target` | The core, `cortex-m0` or `esp32c6 (RV32 core)`. |
| `toolchain` | The compiler's `--version` first line. |
| `policy` | The build flags and the config fragment the node is built with. |
| `required_modules` | The core modules the node links. |

`config` for an `object_ram` figure:

| Field | Meaning |
| --- | --- |
| `target` | `esp32c6` (a static count for the ESP32-C6 class) or the x86-64 host the census measures on. |
| `toolchain` | The host compiler, or `null` for a static count. |
| `policy` | The build and compile-time policies the figure holds for. |

## Worked example: check the manifest in your CI

Write down your own budgets, keyed by figure `id`, in the figure's unit. For example, how much
stack your receive task gives the library, and how much flash your image gives it:

```json
{
  "stack": {"ws_client_transport_t::on_conn, owning delivery": 8192},
  "flash": {"full_node: libtracer component": 200000}
}
```

This script compares a manifest with those budgets. It fails when a figure is over its budget,
or when a budgeted figure is missing from the manifest, so a renamed figure cannot pass
unnoticed:

```{literalinclude} /docs/examples/consumption_budget_check.py
:language: python
```

A CI step that checks the release you are about to adopt (GitHub Actions shown; any CI that runs
Python works the same way):

```yaml
- name: libtracer fits our budgets
  env:
    GH_TOKEN: ${{ github.token }}
    LIBTRACER_VERSION: v0.24.0   # the release you are upgrading to
  run: |
    gh release download "$LIBTRACER_VERSION" --repo avatarsd-llc/libtracer \
      --pattern consumption-manifest.json --dir "$RUNNER_TEMP"
    python3 ci/consumption_budget_check.py "$RUNNER_TEMP/consumption-manifest.json" \
      ci/libtracer-budgets.json
```

Your figures may differ from the manifest's when your build differs from the one named in
`config`: another target, toolchain, Kconfig or set of transports. Compare like with like, or
measure your own image with the same tools.
