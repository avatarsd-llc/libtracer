#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Cortex-M0 required-modules footprint sentinel (ADR-0047 §5).

Cross-compiles the minimum-feature (P0) libtracer node — the "required modules"
a bare-metal MCU links, exercised by the fixed fixture
`cpp/core/tests/footprint/sentinel_node.cpp` — for arm-none-eabi Cortex-M0 with the
MCU profile (`-std=c++23 -Os -fno-exceptions -fno-rtti`, the single-threaded node
fragment `cpp/core/tests/footprint/config` binding `guard_t = tr::no_guard_t`,
`-ffunction-sections -fdata-sections` + `--gc-sections`), links and sizes it,
and gates the flash footprint (text + rodata + data-initializers) at a hard
ceiling. RAM occupancy (data + bss) is reported but not gated — the gate is the
flash budget the doctrine names.

The doctrine (ADR-0047 §1, §5): compile-time / template-metaprogramming
techniques are admissible exactly as far as this gate stays green — the same
codebase serves ESP32-class MCUs and 128-core hosts, and this referee cuts both
ways, catching vtable/erasure bloat AND template-instantiation bloat. When the
module-set work (Waves 1-3) lands, the delta on this number is the evidence.

`--mode` governs the BUDGET VERDICT and nothing else (the ESP-IDF footprint in
tools/esp_size_gate.py is reported only — it carries no ceiling; this Cortex-M0
budget is the one footprint gate):
  * fail — over budget prints `::error::` and exits 1. The default, and what the
    workflow runs (#2116): the doctrine's hard gate (ADR-0047 §5) is in force, and this
    referee catches any regression past the ceiling. The node was over the bound from
    the sentinel's first run until #2116 attributed the overage per translation unit:
    the slice-by-8 CRC-32C tables (8 KiB of `.rodata`) were the standing excess, and
    the sentinel's config fragment binds `kCrc32cSlices = 1`, the NARROW choice.
  * warn — over budget prints `::warning::` and exits 0. For a local run that wants
    the report without the verdict; no workflow uses it.

**The record of what the node measures is the `footprint-cortexm0` artifact
series, not any comment.** Hand-maintained figures in headers go stale and mix
local with CI toolchains — a cross-toolchain spread of ~1 KiB on this fixture
once manufactured a phantom +1,043 B regression (#1138). Every published
number therefore carries the producing toolchain's version string, in the JSON
artifact and in the job summary.

**The drift gate (#1138).** An unreachable budget renders the same verdict
forever, so it cannot distinguish "code grew" from "still over". `--baseline-json`
points at the previous successful main run's artifact; flash growth beyond
`--max-growth-bytes` on a MATCHED toolchain trips `--drift-mode`:
  * warn — the default while the run-over-run noise band is being measured.
  * fail — the ruling is to flip this at ~2× observed noise once a release's
    worth of toolchain-labeled points exists (after the overage re-attribution,
    which also gates the budget-mode flip).
A missing/unreadable baseline or a toolchain mismatch SKIPS the comparison with
a `::notice::` — history absence is not an instrument failure (the current
build still measured), and a cross-toolchain delta is exactly the invalid
comparison this gate exists to refuse.

**A failure to MEASURE is not a budget verdict and `--mode` does not speak for
it.** A missing toolchain, a compile error, a link error, or an unparsable
`size` output is `::error::` + exit 1 in *either* mode. This gate reported
success while measuring nothing twice — once when `REQUIRED_MODULES` lost
`mem_source` and the link failed with an undefined reference, and again for the
seven days after #681 gave `path_key` an optional return that the fixture never
adapted to (#982). Both hid because one flag answered for the instrument as well
as for the budget. Stdlib only.
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile

# The required-modules set: the L0/L1 substrate (bounded pool + segment/view/
# rope), the L2/L3 wire codec (frame + terminus arena decode), and L4 addressing
# (path). No graph runtime, no transports, no threads — the surface v1.md §3.1
# guarantees an MCU can carry. Keep in sync with sentinel_node.cpp's includes.
# mem_source is required since #588: frame.cpp's decode and the fixture both call
# tr::mem::heap_source(). Without it the link fails with an undefined reference —
# which used to be SILENT, because warn mode also answered for the instrument. It
# no longer does (#982): an unlinkable sentinel reds the job in either mode.
REQUIRED_MODULES = (
    "frame", "tlv_arena", "backend_set", "mem_pool", "mem_source", "mem_heap", "rope", "path"
)
FIXTURE = "cpp/core/tests/footprint/sentinel_node.cpp"
DEFAULT_BUDGET = 16 * 1024  # 16 KiB — the ADR-0016 §3 / ADR-0047 §5 Cortex-M0 bound.

# Per-transport rows (#2401). Each row that builds links its fixture (and any core units it
# names) on top of the sentinel node, keeps the fixture's `lt_footprint_row` as a gc root, and
# measures the flash it ADDS to the node: flash(node + row) - flash(node). The pin is that
# delta as measured in the CI image (ghcr.io/avatarsd-llc/libtracer-ci, footprint-cortexm0.yml)
# with PINNED_TOOLCHAIN; growth past it trips --mode like the budget does, and a different
# toolchain skips the comparison (#1138). A transport that cannot be built on a bare-metal
# Cortex-M0 says why instead of carrying a number.
PINNED_TOOLCHAIN = "arm-none-eabi-g++ (15:13.2.rel1-2) 13.2.1 20231009"
_IN_NODE = ("not built here: it needs the graph runtime and lwIP, so the baremetal node "
            "(tools/baremetal_footprint.py, #3260) sizes it")
_NO_SOCKETS = ("not built: needs BSD sockets (newlib has none) and the graph runtime's "
               "net plane, which needs an RTOS binding for config_t::sync_t")
TRANSPORT_ROWS = (
    # (row, fixture, extra core units, pinned flash delta, or the reason it is not built)
    ("CAN framing + reassembly", "cpp/core/tests/footprint/row_can_framing.cpp", (), 1912, None),
    ("CAN transport vertex", None, (), None,
     "not built: can_transport_t is a net-plane vertex (needs an RTOS sync_t binding) and runs "
     "its receive loop on a pthread"),
    ("stream (TCP)", None, (), None, _IN_NODE),
    ("WebSocket", None, (), None, _NO_SOCKETS),
    ("datagram (UDP)", None, (), None, _IN_NODE),
    ("Noise link", None, (), None,
     "not built: header-only, needs a crypto backend (PSA or libsodium) the bare-metal "
     "toolchain does not carry"),
)


def _fmt(n: int | None) -> str:
    """Human-friendly byte count for the markdown table."""
    if n is None:
        return "n/a"
    return f"{n:,} B ({n / 1024:.2f} KiB)"


def _repo_root() -> pathlib.Path:
    """The repository root (this script lives in <root>/tools/)."""
    return pathlib.Path(__file__).resolve().parent.parent


def _run(cmd: list[str], cwd: pathlib.Path) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)


def _toolchain_id(cxx: str, root: pathlib.Path) -> str:
    """The compiler's own identity line (`<cxx> --version`, first line).

    This labels every published number so a cross-toolchain comparison is
    visibly invalid instead of silently plausible (#1138: local gcc 14.3.1 vs
    CI gcc 13.2 differ by ~1 KiB on this fixture). Probe failure returns
    "unknown" rather than erroring — an unrunnable compiler reds the job at the
    compile step, where the diagnostic is better.
    """
    try:
        res = _run([cxx, "--version"], cwd=root)
    except OSError:
        return "unknown"
    if res.returncode != 0 or not res.stdout.strip():
        return "unknown"
    return res.stdout.splitlines()[0].strip()


def _load_baseline(path: str) -> tuple[dict | None, str | None]:
    """Load the previous main run's artifact for the drift comparison.

    Returns (payload, skip_reason); exactly one is non-None. Absence or
    unreadability is a SKIP, not an instrument failure — the current build
    still measured, and the series legitimately starts somewhere (first run,
    expired artifact retention).
    """
    p = pathlib.Path(path)
    if not p.is_file():
        return None, f"baseline {path!r} not present (first run or expired retention)"
    try:
        payload = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return None, f"baseline {path!r} unreadable: {exc}"
    if not isinstance(payload.get("flash_bytes"), int):
        return None, f"baseline {path!r} carries no integer flash_bytes"
    return payload, None


def _compile_and_link(
    cxx: str, mcpu: str, root: pathlib.Path, workdir: pathlib.Path,
    extra: tuple[str, ...] = (), name: str = "sentinel"
) -> pathlib.Path:
    """Compile the required modules + fixture (+ @p extra units) and link the stripped image.

    An object already in @p workdir is reused, so a transport row compiles only its own units.
    A row's fixture defines `lt_footprint_row`, which the link keeps as a gc root.
    Raises RuntimeError with the compiler diagnostic on any failure.
    """
    include = root / "cpp" / "core" / "include"
    cxx_flags = [
        "-std=c++23",
        "-Os",
        "-fno-exceptions",
        "-fno-rtti",
        f"-mcpu={mcpu}",
        "-mthumb",
        "-DNDEBUG",  # release profile: debug-only asserts (view.hpp bounds checks) compile out.
        # Single-backend MCU profile: the destroy dispatch folds to one direct call (ADR-0047 §2).
        "-DLIBTRACER_BACKEND_SET_POOL_ONLY",
        "-ffunction-sections",
        "-fdata-sections",
        "-Wall",
        "-Wextra",
        # The single-threaded node configuration (#1722) — ahead of cpp/core/include.
        f"-I{root / 'cpp' / 'core' / 'tests' / 'footprint' / 'config'}",
        f"-I{include}",
        # The seams core includes (#3253): the std block's sync (a hosted std library) and the
        # posix-sockets block's wait declarations, until a bare-metal platform provides its own.
        f"-I{root / 'cpp' / 'platform' / 'blocks' / 'std' / 'include'}",
        # The inline block's single-executor sync policy, which the node's fragment binds (#2596).
        f"-I{root / 'cpp' / 'platform' / 'blocks' / 'inline' / 'include'}",
        f"-I{root / 'cpp' / 'platform' / 'blocks' / 'posix-sockets' / 'include'}",
        # The CAN framing row's link module (#3254).
        f"-I{root / 'cpp' / 'links' / 'can' / 'include'}",
    ]
    link_flags = [
        "-Os",
        f"-mcpu={mcpu}",
        "-mthumb",
        "--specs=nano.specs",
        "--specs=nosys.specs",
        "-Wl,--gc-sections",
        "-s",  # strip: the sentinel measures the shipped image, not debug info.
    ]

    objects: list[str] = []
    units = [root / "cpp" / "core" / "src" / f"{m}.cpp" for m in REQUIRED_MODULES]
    units.append(root / FIXTURE)
    units += [root / u for u in extra]
    for src in units:
        if not src.is_file():
            raise RuntimeError(f"source not found: {src}")
        obj = workdir / (src.stem + ".o")
        objects.append(str(obj))
        if obj.is_file():
            continue
        res = _run([cxx, *cxx_flags, "-c", str(src), "-o", str(obj)], cwd=root)
        if res.returncode != 0:
            raise RuntimeError(f"compile failed for {src.name}:\n{res.stderr.strip()}")

    elf = workdir / f"{name}.elf"
    roots = ["-Wl,-u,lt_footprint_row"] if extra else []
    res = _run([cxx, *link_flags, *roots, *objects, "-o", str(elf)], cwd=root)
    if res.returncode != 0:
        raise RuntimeError(f"link failed:\n{res.stderr.strip()}")
    return elf


def _archive(ar: str, workdir: pathlib.Path, out: pathlib.Path, root: pathlib.Path) -> None:
    """Write the required modules' objects, without the fixture, as the static archive @p out.

    This is the MCU `libtracer.a` the no-heap link check reads (#1783): the library's own
    objects, compiled with the sentinel's flags, and not the fixture, which may use the heap.
    """
    objects = [str(workdir / f"{m}.o") for m in REQUIRED_MODULES]
    out.unlink(missing_ok=True)
    res = _run([ar, "rcs", str(out), *objects], cwd=root)
    if res.returncode != 0:
        raise RuntimeError(f"archive failed:\n{res.stderr.strip()}")


def _measure(size_tool: str, elf: pathlib.Path, root: pathlib.Path) -> tuple[int, int, int]:
    """Return (text, data, bss) from `<size> <elf>` (Berkeley format).

    For arm-none-eabi bare-metal, `.rodata` folds into the `text` output section,
    so text already covers code + read-only data; the initialized-data image
    (`data`) also lives in flash. Flash footprint = text + data; RAM = data + bss.
    """
    res = _run([size_tool, str(elf)], cwd=root)
    if res.returncode != 0:
        raise RuntimeError(f"size tool failed:\n{res.stderr.strip()}")
    lines = [ln for ln in res.stdout.splitlines() if ln.strip()]
    if len(lines) < 2:
        raise RuntimeError(f"unexpected size output:\n{res.stdout}")
    fields = lines[1].split()
    try:
        text, data, bss = int(fields[0]), int(fields[1]), int(fields[2])
    except (IndexError, ValueError) as exc:
        raise RuntimeError(f"could not parse size row {lines[1]!r}: {exc}") from exc
    return text, data, bss


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cxx", default=os.environ.get("LIBTRACER_ARM_CXX", "arm-none-eabi-g++"),
                    help="C++ cross-compiler (default: arm-none-eabi-g++ or $LIBTRACER_ARM_CXX)")
    ap.add_argument("--size", default=os.environ.get("LIBTRACER_ARM_SIZE", "arm-none-eabi-size"),
                    help="the `size` tool (default: arm-none-eabi-size or $LIBTRACER_ARM_SIZE)")
    ap.add_argument("--mcpu", default="cortex-m0", help="target core (default: cortex-m0)")
    ap.add_argument("--max-flash-bytes", type=int, default=DEFAULT_BUDGET,
                    help=f"hard flash budget (default: {DEFAULT_BUDGET} = 16 KiB)")
    ap.add_argument("--mode", choices=("warn", "fail"), default="fail")
    ap.add_argument("--baseline-json", default=None,
                    help="previous main run's --out-json artifact; enables the drift gate")
    ap.add_argument("--drift-mode", choices=("warn", "fail"), default="warn",
                    help="verdict for flash growth beyond --max-growth-bytes vs the baseline "
                         "(default: warn while the noise band is being measured)")
    ap.add_argument("--max-growth-bytes", type=int, default=0,
                    help="run-over-run flash growth tolerated before --drift-mode trips "
                         "(default: 0 — same toolchain, same fixture; growth is real)")
    ap.add_argument("--out-json", default=None, help="write the numbers as a JSON artifact")
    ap.add_argument("--archive-out", default=None,
                    help="also write the required modules (not the fixture) as this static "
                         "archive, for tools/check_no_heap.py (#1783)")
    ap.add_argument("--ar", default=os.environ.get("LIBTRACER_ARM_AR", "arm-none-eabi-ar"),
                    help="the archiver for --archive-out (default: arm-none-eabi-ar)")
    args = ap.parse_args()

    root = _repo_root()
    cxx = shutil.which(args.cxx) or args.cxx
    size_tool = shutil.which(args.size) or args.size

    def _broken(msg: str) -> int:
        """A gate that cannot measure is BROKEN, and that is never a warning.

        `--mode` governs the budget verdict — whether being over 16 KiB reds the job.
        It has nothing to say about whether the instrument works. Routing both through
        one flag is what let this gate report success while measuring nothing twice
        (#593-era: `REQUIRED_MODULES` lost `mem_source` and the link failed; #681: the
        fixture stopped compiling when `path_key` gained its optional). Both were
        invisible for days because warn mode answered for the instrument as well as
        for the budget. It answers only for the budget now.
        """
        print(f"::error::{msg}")
        return 1

    if not (shutil.which(args.cxx) or pathlib.Path(cxx).is_file()):
        return _broken(f"Cortex-M0 sentinel: cross-compiler {args.cxx!r} not found on PATH")

    toolchain = _toolchain_id(cxx, root)

    try:
        with tempfile.TemporaryDirectory(prefix="cortexm0_sentinel_") as tmp:
            workdir = pathlib.Path(tmp)
            elf = _compile_and_link(cxx, args.mcpu, root, workdir)
            text, data, bss = _measure(size_tool, elf, root)
            row_flash: dict[str, int] = {}
            for row, fixture, units, _pin, _why in TRANSPORT_ROWS:
                if fixture is None:
                    continue
                stem = pathlib.Path(fixture).stem
                r_text, r_data, _ = _measure(
                    size_tool,
                    _compile_and_link(cxx, args.mcpu, root, workdir, (*units, fixture), stem),
                    root)
                row_flash[row] = (r_text + r_data) - (text + data)
            if args.archive_out:
                _archive(args.ar, workdir, pathlib.Path(args.archive_out).resolve(), root)
    except RuntimeError as exc:
        return _broken(f"Cortex-M0 sentinel could not build/measure the required modules: {exc}")

    flash = text + data
    ram = data + bss
    flash_ok = flash <= args.max_flash_bytes
    headroom = args.max_flash_bytes - flash
    verdict = "PASS" if flash_ok else ("WARN" if args.mode == "warn" else "FAIL")
    modules = ", ".join(f"`{m}`" for m in REQUIRED_MODULES)

    # --- drift gate (#1138): read the series the job has always uploaded -----
    # A skip (no baseline, mismatched toolchain) is a ::notice::, never an
    # error — see _load_baseline. A matched-toolchain growth beyond the
    # tolerance trips --drift-mode.
    drift_skip: str | None = None
    drift_delta: int | None = None
    drift_over = False
    baseline: dict | None = None
    if args.baseline_json:
        baseline, drift_skip = _load_baseline(args.baseline_json)
        if baseline is not None:
            base_tc = baseline.get("toolchain", "unknown")
            if base_tc != toolchain or toolchain == "unknown":
                drift_skip = (
                    f"toolchain changed ({base_tc!r} -> {toolchain!r}) — a cross-toolchain "
                    f"flash delta is not a drift signal (~1 KiB spread on this fixture, #1138)"
                )
                baseline = None
            else:
                drift_delta = flash - baseline["flash_bytes"]
                drift_over = drift_delta > args.max_growth_bytes
    else:
        drift_skip = "no --baseline-json given"

    lines = [
        f"## libtracer Cortex-M0 footprint — required modules ({args.mcpu})",
        "",
        f"Profile: `arm-none-eabi-g++ -std=c++23 -Os -fno-exceptions -fno-rtti` + the "
        f"single-threaded node fragment (`cpp/core/tests/footprint/config`) + `--gc-sections`, "
        f"stripped.",
        f"Required modules: {modules} + the `sentinel_node` fixture.",
        f"Toolchain: `{toolchain}` — compare flash numbers ONLY within one toolchain.",
        "",
        "| Section | Bytes |",
        "| --- | --- |",
        f"| text (code + .rodata) | {_fmt(text)} |",
        f"| data (initialized RAM, flash-backed) | {_fmt(data)} |",
        f"| bss (zero RAM) | {_fmt(bss)} |",
        f"| **flash footprint** (text + data) | **{_fmt(flash)}** |",
        f"| RAM occupancy (data + bss) | {_fmt(ram)} |",
        f"| flash budget (mode={args.mode}) | {_fmt(args.max_flash_bytes)} |",
        "",
        f"**Sentinel: {verdict}** — flash {_fmt(flash)} vs budget {_fmt(args.max_flash_bytes)} "
        + (f"({_fmt(headroom)} headroom)." if flash_ok
           else f"(**over by {_fmt(-headroom)}**)."),
        "",
    ]
    # --- per-transport rows (#2401) ------------------------------------------
    rows_pinned = toolchain == PINNED_TOOLCHAIN
    rows_over: list[str] = []
    rows_json: list[dict] = []
    lines += [
        "### Per-transport flash rows (added to the node above)",
        "",
        "| Transport | Flash added | Pin | Verdict |",
        "| --- | --- | --- | --- |",
    ]
    for row, _fixture, _units, pin, why in TRANSPORT_ROWS:
        if why is not None:
            lines.append(f"| {row} | {why} | n/a | not built |")
            rows_json.append({"row": row, "built": False, "reason": why})
            continue
        got = row_flash[row]
        if not rows_pinned:
            row_verdict = "SKIP (toolchain differs from the pin's)"
        elif got > pin:
            row_verdict = "WARN" if args.mode == "warn" else "FAIL"
            rows_over.append(f"{row}: {got:,} B > pin {pin:,} B")
        else:
            row_verdict = "PASS" if got == pin else f"PASS ({pin - got:,} B under: re-pin down)"
        lines.append(f"| {row} | {_fmt(got)} | {_fmt(pin)} | {row_verdict} |")
        rows_json.append({"row": row, "built": True, "flash_bytes": got, "pin_bytes": pin,
                          "verdict": row_verdict})
    lines += [
        "",
        f"Pins measured with `{PINNED_TOOLCHAIN}`"
        + ("." if rows_pinned else f"; this run's toolchain differs, so no row is compared."),
        "",
    ]
    if drift_delta is not None:
        base_commit = (baseline.get("commit") or "unknown")[:12]
        drift_verdict = ("OK" if not drift_over
                         else ("WARN" if args.drift_mode == "warn" else "FAIL"))
        lines += [
            f"**Drift vs previous main ({base_commit}): {drift_verdict}** — "
            f"{drift_delta:+,} B flash ({_fmt(baseline['flash_bytes'])} -> {_fmt(flash)}), "
            f"tolerance {args.max_growth_bytes:,} B, same toolchain.",
            "",
        ]
    else:
        lines += [f"Drift gate: skipped — {drift_skip}.", ""]
    report = "\n".join(lines)
    print(report)
    step_summary = os.environ.get("GITHUB_STEP_SUMMARY")
    if step_summary:
        with open(step_summary, "a", encoding="utf-8") as f:
            f.write(report + "\n")

    if args.out_json:
        payload = {
            "mcpu": args.mcpu,
            "required_modules": list(REQUIRED_MODULES),
            "toolchain": toolchain,
            "commit": os.environ.get("GITHUB_SHA"),
            "text_bytes": text,
            "data_bytes": data,
            "bss_bytes": bss,
            "flash_bytes": flash,
            "ram_bytes": ram,
            "max_flash_bytes": args.max_flash_bytes,
            "headroom_bytes": headroom,
            "mode": args.mode,
            "verdict": verdict,
            "transport_rows": rows_json,
        }
        pathlib.Path(args.out_json).write_text(json.dumps(payload, indent=2) + "\n", encoding="utf-8")

    rc = 0

    if not rows_pinned:
        print(f"::notice::Cortex-M0 transport rows not compared: toolchain {toolchain!r} is not "
              f"the pins' {PINNED_TOOLCHAIN!r} (#1138)")
    elif rows_over:
        grew = ("Cortex-M0 per-transport flash rows grew past their pins (#2401): "
                + "; ".join(rows_over))
        if args.mode == "fail":
            print(f"::error::{grew}")
            rc = 1
        else:
            print(f"::warning::{grew} (warn mode: not failing the job)")

    if drift_skip is not None:
        print(f"::notice::Cortex-M0 drift gate skipped: {drift_skip}")
    elif drift_over:
        grew = (
            f"Cortex-M0 required-modules flash grew {drift_delta:+,} B vs the previous main "
            f"measurement ({_fmt(baseline['flash_bytes'])} -> {_fmt(flash)}, tolerance "
            f"{args.max_growth_bytes:,} B, toolchain `{toolchain}`) (#1138)"
        )
        if args.drift_mode == "fail":
            print(f"::error::{grew}")
            rc = 1
        else:
            print(f"::warning::{grew} (drift warn mode: not failing the job — attribute the growth)")

    if flash_ok:
        return rc
    over = (
        f"Cortex-M0 required-modules flash footprint {_fmt(flash)} exceeds the "
        f"{_fmt(args.max_flash_bytes)} budget by {_fmt(-headroom)} (ADR-0047 §5)"
    )
    if args.mode == "fail":
        print(f"::error::{over}")
        return 1
    print(f"::warning::{over} (warn mode: not failing the job — tighten or investigate)")
    return rc


if __name__ == "__main__":
    sys.exit(main())
