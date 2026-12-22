#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""The release's consumption manifest: what libtracer measurably consumes (#2892).

Budgets belong to the application, not to the library. Each release therefore publishes the
library's measured consumption in one machine-readable file, so that an application can
compare it with its own budgets in its own CI. Every figure in it is measured consumption
for this release, nothing more: the application decides what it can afford.

The manifest adds no measurement of its own. It merges artifacts that the gates already
produce on the tagged commit:

* `build`: the merge.
  * `--size IMAGE=PATH`: the `--out-json` of tools/esp_size_gate.py, once per image
    (esp-idf.yml's `footprint-esp32c6` for full_node, `footprint-transports-esp32c6` for
    transport_footprint). It gives the flash per transport row, the libtracer component's
    flash and static RAM, and its per-memory-type breakdown (DIRAM included).
  * `--stack IMAGE=PATH`: the `--out-json` of tools/esp_stack_gate.py, the worst static stack
    per delivery arm of the receive path.
  * `--node NODE=PATH`: the JSON of a required-modules node measured on its own, once per
    node: `cortexm0` is tools/cortexm0_footprint.py's (footprint-cortexm0.yml's
    `footprint-cortexm0`), `rv32` is tools/rv32_footprint.py's (esp-idf.yml's
    `rv32-footprint`). It gives the node's flash and static RAM.
  * The per-object RAM: the `ram_per_peer` family of the counted ledger
    (cpp/bench/ledger/ram_per_peer.json, resolved through cpp/bench/ram_census_pins.json). Those pins
    are what counted-ledger.yml gates, in fail mode, on the tagged commit, so in the tagged
    checkout they are the measured figures.
  * Each figure carries its build configuration: target, toolchain, and the image's
    sdkconfig.defaults (the Kconfig it was built under), or the ledger's host policy.
* `render`: a manifest as the docs page's Markdown tables.

The gates' pins and verdicts are deliberately left out. The manifest reports figures and gates
nothing; the pins stay as regression tripwires on our own code. The schema is
docs/_extra/consumption-manifest.schema.json (published at the docs site's root), and
docs/consumption-manifest.md documents every field. Stdlib only.
"""
from __future__ import annotations

import argparse
import json
import pathlib
import sys
from typing import Any

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "cpp" / "bench"))

SCHEMA_VERSION = 1
SCHEMA_URL = "https://avatarsd-llc.github.io/libtracer/consumption-manifest.schema.json"
FRAMING = ("Measured consumption for this release. Each figure reports what the library "
           "consumed in the build named beside it; compare it with your application's own "
           "budget.")
EXAMPLES = REPO / "cpp" / "integrations" / "esp-idf" / "examples"
HOST = "x86-64 host (Linux)"
#: The required-modules nodes: (label, target, flash key, RAM key, what flash counts).
NODES = {
    "cortexm0": ("Cortex-M0 node", "cortex-m0", "flash_bytes", "ram_bytes", "text+data"),
    "rv32": ("RV32 node", "esp32c6 (RV32 core)", "flash", "ram",
             "text+rodata+unwind+init_array+data"),
}
NODE_POLICY = ("the required-modules node (cpp/core/tests/footprint), -Os, -fno-exceptions, "
               "-fno-rtti, --gc-sections, config fragment cpp/core/tests/footprint/config")


def kconfig(image: str) -> dict[str, str]:
    """The `CONFIG_*` lines of @p image's sdkconfig.defaults: the Kconfig it was built under."""
    path = EXAMPLES / image / "sdkconfig.defaults"
    out = {}
    for line in path.read_text(encoding="utf-8").splitlines():
        if line.startswith("CONFIG_") and "=" in line:
            key, value = line.split("=", 1)
            out[key] = value
    return out


def image_config(image: str, target: str, toolchain: str) -> dict[str, Any]:
    """The build configuration of a figure measured on one ESP-IDF example image."""
    return {"target": target, "toolchain": toolchain, "image": image,
            "sdkconfig_defaults": f"cpp/integrations/esp-idf/examples/{image}/sdkconfig.defaults",
            "kconfig": kconfig(image)}


def size_figures(image: str, gate: dict[str, Any]) -> tuple[list[dict], list[dict]]:
    """Flash and static-RAM figures from one esp_size_gate JSON."""
    cfg = image_config(image, gate["target"], gate["toolchain"])
    flash = [{"id": f"{image}: libtracer component", "scope": "component",
              "value": gate["component_flash_bytes"], "unit": "bytes",
              "measure": "text+rodata of the libtracer archive after --gc-sections",
              "config": cfg}]
    for row in gate.get("transport_rows", []):
        if not row.get("linked") or "reason" in row:
            continue  # not linked in this image, or measured on the other one
        flash.append({"id": f"{image}: {row['row']}", "scope": "transport",
                      "value": row["flash_bytes"], "unit": "bytes",
                      "measure": "text+rodata the transport's own objects keep", "config": cfg})
    ram = [{"id": f"{image}: libtracer component", "scope": "component",
            "value": gate["component_static_ram_bytes"], "unit": "bytes",
            "measure": "data+bss+iram of the libtracer archive",
            "by_memory_type": gate["component_breakdown"], "config": cfg}]
    return flash, ram


def stack_figures(image: str, gate: dict[str, Any]) -> list[dict]:
    """Worst-case static stack figures from one esp_stack_gate JSON."""
    cfg = image_config(image, gate["target"], gate["toolchain"])
    return [{"id": f"esp_ws_client_link_t::recv_loop, {row['arm']} delivery",
             "entry_point": "esp_ws_client_link_t::recv_loop", "arm": row["arm"],
             "value": row["stack_bytes"], "unit": "bytes",
             "measure": "worst static path from the entry point, gcc -fcallgraph-info=su; "
                        "application handlers and platform frames excluded",
             "config": cfg} for row in gate["rows"]]


def object_ram_figures() -> list[dict]:
    """Per-object RAM from the counted ledger's `ram_per_peer` family, as the tag gates it."""
    import counted_ledger  # cpp/bench/: the ledger's own resolution of the census-backed rows

    family = next(f for f in counted_ledger.load_ledger() if f["family"] == "ram_per_peer")
    out = []
    for row in family["rows"]:
        target = HOST if row["target"] == "WIDE" else "esp32c6"
        if row["source"] == "static":
            cfg = {"target": target, "toolchain": None,
                   "policy": "static count read from the code (see basis)"}
        else:
            cfg = {"target": target, "toolchain": family.get("toolchain"),
                   "policy": "cpp/bench/ Release build, default compile-time policies; "
                             f"instrument {row.get('instrument', family['instrument'])}"}
        fig = {"id": row["id"], "value": row["value"], "unit": row.get("unit", family["unit"]),
               "method": "static" if row["source"] == "static" else "measured", "config": cfg}
        if row.get("basis"):
            fig["basis"] = row["basis"]
        out.append(fig)
    return out


def node_figures(node: str, gate: dict[str, Any]) -> list[dict]:
    """Flash and static-RAM figures of one required-modules node, from its gate's JSON."""
    label, target, flash_key, ram_key, flash_measure = NODES[node]
    cfg = {"target": target, "toolchain": gate["toolchain"], "policy": NODE_POLICY,
           "required_modules": list(gate["required_modules"])}
    return [{"id": f"{label}: flash", "scope": "flash", "value": gate[flash_key],
             "unit": "bytes", "measure": f"{flash_measure} of the linked node", "config": cfg},
            {"id": f"{label}: static RAM", "scope": "static_ram", "value": gate[ram_key],
             "unit": "bytes", "measure": "data+bss of the linked node", "config": cfg}]


def node_pairs(values: list[str]) -> list[tuple[str, dict[str, Any]]]:
    """Parse repeated `NODE=PATH` options and load each JSON."""
    out = []
    for v in values:
        node, sep, path = v.partition("=")
        if not sep or node not in NODES:
            raise SystemExit(f"--node wants NODE=PATH with NODE one of {sorted(NODES)}, got {v!r}")
        out.append((node, json.loads(pathlib.Path(path).read_text(encoding="utf-8"))))
    return out


def pairs(values: list[str], flag: str) -> list[tuple[str, dict[str, Any]]]:
    """Parse repeated `IMAGE=PATH` options and load each JSON."""
    out = []
    for v in values:
        image, sep, path = v.partition("=")
        if not sep:
            raise SystemExit(f"{flag} wants IMAGE=PATH, got {v!r}")
        if not (EXAMPLES / image / "sdkconfig.defaults").exists():
            raise SystemExit(f"{flag}: no example image {image!r} under {EXAMPLES}")
        out.append((image, json.loads(pathlib.Path(path).read_text(encoding="utf-8"))))
    return out


def build(release: str, commit: str, sizes: list[str], stacks: list[str],
          nodes: list[str] = ()) -> dict[str, Any]:
    """The manifest for @p release at @p commit."""
    flash: list[dict] = []
    ram: list[dict] = []
    for image, gate in pairs(sizes, "--size"):
        f, r = size_figures(image, gate)
        flash += f
        ram += r
    stack = [fig for image, gate in pairs(stacks, "--stack") for fig in stack_figures(image, gate)]
    node = [fig for name, gate in node_pairs(list(nodes)) for fig in node_figures(name, gate)]
    return {"$schema": SCHEMA_URL, "schema_version": SCHEMA_VERSION, "library": "libtracer",
            "release": release, "commit": commit, "framing": FRAMING, "stack": stack,
            "flash": flash, "static_ram": ram, "object_ram": object_ram_figures(), "node": node}


def check(manifest: dict[str, Any], schema: dict[str, Any]) -> list[str]:
    """The manifest against the schema's required keys and closed objects; stdlib only."""
    problems = []
    defs = schema["$defs"]

    def walk(obj: Any, spec: dict[str, Any], where: str) -> None:
        if "$ref" in spec:
            spec = defs[spec["$ref"].rsplit("/", 1)[1]]
        if spec.get("type") == "object" and isinstance(obj, dict):
            props = spec.get("properties", {})
            problems.extend(f"{where}: missing {k!r}" for k in spec.get("required", [])
                            if k not in obj)
            if spec.get("additionalProperties") is False:
                problems.extend(f"{where}: unknown {k!r}" for k in obj if k not in props)
            for k, v in obj.items():
                if k in props:
                    walk(v, props[k], f"{where}.{k}")
        elif spec.get("type") == "array" and isinstance(obj, list):
            for i, v in enumerate(obj):
                walk(v, spec.get("items", {}), f"{where}[{i}]")
        if "const" in spec and obj != spec["const"]:
            problems.append(f"{where}: {obj!r} != {spec['const']!r}")

    walk(manifest, schema, "manifest")
    return problems


def render(manifest: dict[str, Any] | None) -> str:
    """The docs page's figures section for @p manifest (None: no release has one yet)."""
    if manifest is None:
        return ("# Consumption figures\n\n```{note}\nThe consumption manifest is first "
                "published with the next release. Until then this page has no figures; the "
                "format is described in "
                "[the consumption manifest](consumption-manifest.md).\n```\n")
    lines = [f"# Consumption figures: {manifest['release']}", "",
             f"Measured consumption for this release ({manifest['release']}, commit "
             f"`{manifest['commit'][:12]}`). Each figure reports what the library consumed in the "
             "build named beside it; your application's budget is yours to set. The "
             "machine-readable file is "
             "[consumption-manifest.json](https://avatarsd-llc.github.io/libtracer/consumption-manifest.json); its format is described in "
             "[the consumption manifest](consumption-manifest.md).", ""]
    for key, title in (("stack", "Stack"), ("flash", "Flash"), ("static_ram", "Static RAM"),
                       ("object_ram", "Per-object RAM"), ("node", "Required-modules node")):
        if key not in manifest:
            continue  # a section a release's manifest predates
        lines += [f"## {title}", "", "| Figure | Value | Target | Toolchain |",
                  "| --- | --- | --- | --- |"]
        for fig in manifest[key]:
            cfg = fig["config"]
            lines.append(f"| {fig['id']} | {fig['value']:,} {fig['unit']} | {cfg['target']} | "
                         f"{cfg.get('toolchain') or 'n/a'} |")
        lines.append("")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="merge the gates' artifacts into a manifest")
    b.add_argument("--release", required=True, help="the release tag, e.g. v0.24.0")
    b.add_argument("--commit", required=True, help="the tagged commit's full SHA")
    b.add_argument("--size", action="append", default=[], help="IMAGE=esp_size_gate JSON")
    b.add_argument("--stack", action="append", default=[], help="IMAGE=esp_stack_gate JSON")
    b.add_argument("--node", action="append", default=[],
                   help="NODE=required-modules node JSON (cortexm0, rv32)")
    b.add_argument("--out", required=True)
    r = sub.add_parser("render", help="a manifest as the docs page's Markdown")
    r.add_argument("--manifest", help="the manifest; absent or missing: the placeholder page")
    r.add_argument("--out", required=True)
    args = ap.parse_args(argv)

    if args.cmd == "render":
        path = pathlib.Path(args.manifest) if args.manifest else None
        manifest = None
        try:
            manifest = json.loads(path.read_text(encoding="utf-8")) if path else None
            if manifest is not None and not isinstance(manifest, dict):
                raise ValueError("not a JSON object")
            if manifest is not None:
                render(manifest)  # a manifest missing a field it renders is corrupt too
        except (OSError, ValueError, KeyError, TypeError) as err:
            if path and path.exists():
                print(f"::warning::{path} is not a readable manifest ({err}); rendering the placeholder")
            manifest = None
        pathlib.Path(args.out).write_text(render(manifest), encoding="utf-8")
        return 0
    if not args.size or not args.stack:
        print("::error::a manifest needs at least one --size and one --stack artifact")
        return 1
    manifest = build(args.release, args.commit, args.size, args.stack, args.node)
    schema_path = REPO / "docs" / "_extra" / "consumption-manifest.schema.json"
    problems = check(manifest, json.loads(schema_path.read_text(encoding="utf-8")))
    if problems:
        print("::error::the manifest does not match its schema: " + "; ".join(problems))
        return 1
    pathlib.Path(args.out).write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"consumption manifest {args.release}: {len(manifest['stack'])} stack, "
          f"{len(manifest['flash'])} flash, {len(manifest['static_ram'])} static RAM, "
          f"{len(manifest['object_ram'])} per-object RAM, {len(manifest['node'])} node "
          f"figures -> {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
