#!/usr/bin/env python3
"""Regression-test the Wireshark libtracer dissector against the conformance vectors.

The dissector's byte-walking logic lives in tools/wireshark/libtracer.lua and is
exercised through its ``--decode-json`` CLI mode — the SAME code Wireshark runs,
no reimplementation. Each vector under tests/conformance/vectors/v1/ carries an
``input.bin`` (raw frame) and an ``expected.json`` (the reference decode); this
harness feeds every frame through the Lua decoder and asserts agreement.

Lua backend resolution, in order:
  1. a ``lua`` / ``lua5.4`` / ``luajit`` binary on PATH (the CI path), or $LUA;
  2. the ``lupa`` Python package (embedded Lua), if importable.
If neither is available the run SKIPs (exit 0) with a clear message, so the
harness never fails a machine that simply lacks a Lua runtime.

Usage: python3 tools/wireshark/tests/run_tests.py [--vectors DIR] [-v]
"""
from __future__ import annotations

import argparse
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
LUA_FILE = REPO / "tools" / "wireshark" / "libtracer.lua"
DEFAULT_VECTORS = REPO / "tests" / "conformance" / "vectors" / "v1"


# --------------------------------------------------------------------------- #
# Rendered-address expectations — RFC-0029 PAIR elements
# --------------------------------------------------------------------------- #
# The BYTES are the shared corpus's; the RENDERING is this tool's own invention
# (`<pair:3@1>` is a Wireshark spelling, not a wire fact), so it is pinned here
# rather than added to expected.json, where it would constrain the C++/Rust/TS
# harnesses to a display decision none of them makes.
#
# Each key names a case under tests/conformance/vectors/v1/; the frame asserted
# is that case's own input.bin. `pairs` pins the two u32 fields as NUMBERS as
# well as the string, so a swapped index and generation cannot hide inside a
# spelling that still looks plausible.
#
# Every key MUST match a case that actually ran — main() fails on an unmatched
# one. A renamed or deleted vector would otherwise take its assertion with it and
# leave a green run behind, which is the failure mode that makes a suite lie.
VECTOR_RENDERINGS = {
    # NAME, PAIR, NAME: a chain mixing both element kinds.
    "path/element-pair-encode": {
        "path": "/net/<pair:3@1>/temp",
        "pairs": [{"index": 3, "generation": 1, "bad_len": None}],
    },
    # Kind 0x16 with a 7-byte payload: a malformed ADDRESS, deliberately not
    # rendered as a pair. The frame stays codec-valid — a packed body is opaque
    # to the codec — so `invalid` must remain false.
    "path/element-pair-bad-len": {
        "path": "/sensor/<pair:bad-len=7>",
        "pairs": [{"index": None, "generation": None, "bad_len": 7}],
        "frame_invalid": False,
    },
    # Kind 0x16 with a 4-byte payload: RFC-0027's retired label (RFC-0029 §5.3),
    # malformed like any other length but 8.
    "path/path-escape-in-key-context": {
        "path": "/sensor/<pair:bad-len=4>",
        "pairs": [{"index": None, "generation": None, "bad_len": 4}],
        "frame_invalid": False,
    },
    # The plain rendering, pinned so the PAIR arm cannot regress it on its way past.
    "path/path-sensor-temp": {"path": "/sensor/temp", "pairs": []},
}

# Frames no conformance vector carries, because they are shapes that never
# legitimately reach the wire — but the dissector renders them and an operator
# will meet them in a hostile or buggy capture, so the rendering is pinned.
SYNTHETIC_FRAMES = [
    (
        # A FOREIGN escape kind (0x17) with a two-byte payload: not a pair, and
        # its payload must not be read as one. Rendered by the generic escape arm.
        "path-foreign-kind",
        "06000C000673656E736F72001702AABB",
        {
            "path": "/sensor/<esc:17=AABB>",
            "pairs": [],
            "frame_invalid": False,
        },
    ),
    (
        # A FOREIGN escape kind (0x17) whose payload is EIGHT bytes — the length a
        # pair has. It catches a dissector that branches on length and skips the
        # kind clause, and that mis-read is a mis-delivery rather than an error.
        "path-foreign-kind-eight-bytes",
        "060012000673656E736F72001708DEADBEEFDEADBEEF",
        {
            "path": "/sensor/<esc:17=DEADBEEFDEADBEEF>",
            "pairs": [],
            "frame_invalid": False,
        },
    ),
]

# FIELD selectors with a generation VALUE that the reference decoder refuses with
# INVALID_PATH (`selector_to_field`): the dissector flags the selector malformed.
# (name, hex, rendered selector, a substring of the malformed reason)
SYNTHETIC_FIELDS = [
    # The generation VALUE is 3 bytes; it must be exactly 4.
    ("field-generation-short",
     "1040230002000B0073756273637269626572730100040000000000010003000100000100010001",
     ":subscribers[0]", "generation is 3 bytes"),
    # A generation on a SCALAR level; only an ELEMENT level names an entry.
    ("field-generation-on-scalar",
     "1040240002000B007375627363726962657273010004000000000001000400010000000100010000",
     ":subscribers[0]", "non-ELEMENT"),
    # A generation on a WILDCARD level.
    ("field-generation-on-wildcard",
     "1040240002000B007375627363726962657273010004000000000001000400010000000100010002",
     ":subscribers[*]", "non-ELEMENT"),
    # A generation on two levels; a selector names at most one entry.
    ("field-generation-twice",
     "10403E0002000B0073756273637269626572730100040000000000010004000100000001000100010200010078010004000000000001000400010000000100010001",
     ":subscribers[0] (generation 1).x[0]", "more than one generation"),
]


# --------------------------------------------------------------------------- #
# Lua backend
# --------------------------------------------------------------------------- #
class LuaBackend:
    """Decode a hex frame to the dissector's JSON via whatever Lua we can find."""

    def decode(self, hexstr: str) -> dict:
        raise NotImplementedError

    @staticmethod
    def find() -> "LuaBackend | None":
        for cand in (os.environ.get("LUA"), "lua", "lua5.4", "lua5.3", "luajit"):
            if cand and shutil.which(cand):
                return _BinaryLua(cand)
        try:
            import lupa  # noqa: F401
            return _LupaLua()
        except Exception:
            return None


class _BinaryLua(LuaBackend):
    def __init__(self, exe: str):
        self.exe = exe
        self.name = f"binary:{exe}"

    def decode(self, hexstr: str) -> dict:
        out = subprocess.run(
            [self.exe, str(LUA_FILE), "--decode-json", hexstr],
            capture_output=True, text=True, check=True,
        )
        return json.loads(out.stdout.strip())


class _LupaLua(LuaBackend):
    def __init__(self):
        from lupa import LuaRuntime
        self.L = LuaRuntime(unpack_returned_tuples=True)
        self.M = self.L.eval(f'dofile([[{LUA_FILE}]])')
        self.name = "lupa"

    def decode(self, hexstr: str) -> dict:
        # hex is pure ASCII, so it survives the Python<->Lua string boundary.
        return json.loads(self.M.decode_json(hexstr))


# --------------------------------------------------------------------------- #
# Comparison
# --------------------------------------------------------------------------- #
def type_code_from_expected(s: str) -> int:
    # expected.json spells types as e.g. "0x09 STATUS".
    return int(s.split()[0], 16)


def first_field_str(node: dict) -> str | None:
    """The rendered selector of the first FIELD in the decoded tree, or None.

    FIELD appears both as a whole vector (the `field/` category) and nested
    inside FWD, so the search is depth-first over the decoded children.
    """
    fld = node.get("field")
    if isinstance(fld, dict) and fld.get("str"):
        return fld["str"]
    for child in node.get("children") or []:
        got = first_field_str(child)
        if got is not None:
            return got
    return None


def first_path_node(node: dict) -> dict | None:
    """The first node carrying a reconstructed address, depth-first, or None.

    PATH appears both as a whole vector (the `path` category)
    and nested inside FWD, so the search mirrors `first_field_str`.
    """
    if node.get("path_str") is not None:
        return node
    for child in node.get("children") or []:
        got = first_path_node(child)
        if got is not None:
            return got
    return None


def check_rendering(frame: dict, want: dict) -> list[str]:
    """Assert the rendered address and the decoded PAIR elements of one frame."""
    fails: list[str] = []

    node = first_path_node(frame)
    if node is None:
        return [f"expected a PATH rendering {want['path']!r}, decoder found no path"]

    if node.get("path_str") != want["path"]:
        fails.append(f"path {node.get('path_str')!r} != {want['path']!r}")

    got_pairs = node.get("path_pairs") or []
    exp_pairs = want["pairs"]
    if len(got_pairs) != len(exp_pairs):
        fails.append(f"path PAIR count {len(got_pairs)} != {len(exp_pairs)}")
    else:
        for i, el in enumerate(exp_pairs):
            for key in ("index", "generation", "bad_len"):
                if got_pairs[i].get(key) != el[key]:
                    fails.append(
                        f"path PAIR[{i}].{key} {got_pairs[i].get(key)!r} != {el[key]!r}")

    # A malformed element is a bad ADDRESS, not a bad frame: `frame_invalid` pins
    # that the dissector did not escalate a resolver-tier refusal to a codec one.
    if "frame_invalid" in want:
        got_invalid = bool(frame.get("invalid"))
        if got_invalid != want["frame_invalid"]:
            fails.append(f"frame invalid={got_invalid}, expected {want['frame_invalid']}")

    return fails


def frame_bytes(case: Path, exp: dict) -> str:
    """Hex of the frame under test: input.bin | reject.bin | the expected `hex`."""
    for fn in ("input.bin", "reject.bin"):
        if (case / fn).exists():
            return (case / fn).read_bytes().hex().upper()
    return exp["hex"].upper()  # reject vectors ship bytes in the hex field only


def check_vector(case: Path, backend: LuaBackend, verbose: bool, rendered: set) -> list[str]:
    """Return a list of failure strings (empty == pass).

    `rendered` collects the VECTOR_RENDERINGS keys whose assertion actually ran,
    so main() can fail on one that never did.
    """
    exp = json.loads((case / "expected.json").read_text())
    hexstr = frame_bytes(case, exp)
    fails: list[str] = []

    got = backend.decode(hexstr)
    frame = got["frame"]

    # A `reject` vector is a FRAME-CODEC reject: the decoder MUST flag it invalid
    # (reserved bit / sentinel), or, for FRAME_TRUNCATED, report the bytes it is
    # still missing — the dissector's reassembly signal, not an invalid frame.
    # Note `fwd-wildcard-reject` is NOT one of these — it is codec-valid,
    # rejected only at the graph resolution layer.
    reject = exp.get("reject")
    if reject:
        if reject == "FRAME_TRUNCATED":
            if not frame.get("need_more"):
                fails.append("reject vector (FRAME_TRUNCATED) did not report missing bytes")
        elif not frame.get("invalid"):
            fails.append(f"reject vector ({reject}) was not flagged invalid")
        if verbose:
            print(f"  [{'PASS' if not fails else 'FAIL'}] "
                  f"{case.parent.name}/{case.name}: {got['summary']}")
        return fails

    # Byte accounting: for well-formed vectors the frame spans the whole file.
    if "total_bytes" in exp and frame.get("total_len") != exp["total_bytes"]:
        fails.append(f"total_len {frame.get('total_len')} != {exp['total_bytes']}")

    dec = exp.get("decoded") or {}

    if isinstance(dec.get("type"), str):
        want = type_code_from_expected(dec["type"])
        if frame.get("type") != want:
            fails.append(f"type 0x{frame.get('type'):02X} != 0x{want:02X}")

    if isinstance(dec.get("opt"), dict):
        for bit in ("PL", "TS", "CR", "LL", "CW", "TF"):
            if bit in dec["opt"] and frame["opt"].get(bit) != dec["opt"][bit]:
                fails.append(f"opt.{bit} {frame['opt'].get(bit)} != {dec['opt'][bit]}")

    if "length" in dec and frame.get("length") != dec["length"]:
        fails.append(f"length {frame.get('length')} != {dec['length']}")

    if isinstance(dec.get("payload"), str) and dec["payload"]:
        if (frame.get("payload_hex") or "").upper() != dec["payload"].upper():
            fails.append(f"payload {frame.get('payload_hex')} != {dec['payload']}")

    # Trailer CRC: compare width/value if given, and always require verification.
    exp_crc = (dec.get("trailer") or {}).get("crc")
    got_crc = (frame.get("trailer") or {}).get("crc")
    if exp_crc:
        if not got_crc:
            fails.append("expected a CRC trailer, decoder found none")
        else:
            if exp_crc.get("width") and got_crc["width"] != exp_crc["width"]:
                fails.append(f"crc width {got_crc['width']} != {exp_crc['width']}")
            if exp_crc.get("value") and int(got_crc["stored"], 16) != int(exp_crc["value"], 16):
                fails.append(f"crc value {got_crc['stored']} != {exp_crc['value']}")
    if got_crc and not got_crc["ok"]:
        fails.append(f"CRC verification FAILED (stored {got_crc['stored']} computed {got_crc['computed']})")

    # FIELD selector: the full source spelling, so `:x`, `:x[]`, `:x[N]` and
    # `:x[*]` cannot silently collapse onto one another (#587). Only asserted
    # for vectors that declare it, so unrelated vectors need no edit.
    if isinstance(dec.get("field"), str):
        got_field = first_field_str(frame)
        if got_field != dec["field"]:
            fails.append(f"field {got_field!r} != {dec['field']!r}")

    # Children (PATH NAME segments etc.).
    if isinstance(dec.get("children"), list):
        gc = frame.get("children") or []
        if len(gc) != len(dec["children"]):
            fails.append(f"child count {len(gc)} != {len(dec['children'])}")
        else:
            for i, ec in enumerate(dec["children"]):
                if isinstance(ec.get("type"), str):
                    want = type_code_from_expected(ec["type"])
                    if gc[i].get("type") != want:
                        fails.append(f"child[{i}] type mismatch")
                if "length" in ec and gc[i].get("length") != ec["length"]:
                    fails.append(f"child[{i}] length {gc[i].get('length')} != {ec['length']}")
                if ec.get("payload_utf8"):
                    got_txt = bytes.fromhex(gc[i].get("payload_hex", "")).decode("utf-8", "replace")
                    if got_txt != ec["payload_utf8"]:
                        fails.append(f"child[{i}] utf8 {got_txt!r} != {ec['payload_utf8']!r}")

    key = f"{case.parent.name}/{case.name}"
    want_render = VECTOR_RENDERINGS.get(key)
    if want_render is not None:
        fails += check_rendering(frame, want_render)
        rendered.add(key)

    if verbose:
        status = "PASS" if not fails else "FAIL"
        print(f"  [{status}] {case.parent.name}/{case.name}: {got['summary']}")
    return fails


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--vectors", default=str(DEFAULT_VECTORS))
    ap.add_argument("-v", "--verbose", action="store_true")
    args = ap.parse_args()

    backend = LuaBackend.find()
    if backend is None:
        print("SKIP: no Lua runtime found (install lua5.4 or `pip install lupa`).")
        return 0
    print(f"Lua backend: {backend.name}")

    vroot = Path(args.vectors)
    cases = sorted(p.parent for p in vroot.rglob("expected.json"))
    if not cases:
        print(f"No vectors under {vroot}")
        return 1

    total, failed = 0, 0
    rendered: set = set()
    for case in cases:
        if not any((case / fn).exists() for fn in ("input.bin", "reject.bin")):
            continue
        total += 1
        try:
            fails = check_vector(case, backend, args.verbose, rendered)
        except Exception as e:  # decoder crash on a vector is itself a failure
            fails = [f"decoder raised: {e}"]
        if fails:
            failed += 1
            print(f"FAIL {case.parent.name}/{case.name}")
            for msg in fails:
                print(f"     - {msg}")

    # Frames the shared corpus does not carry (see SYNTHETIC_FRAMES).
    for name, hexstr, want in SYNTHETIC_FRAMES:
        total += 1
        try:
            got = backend.decode(hexstr)
            fails = check_rendering(got["frame"], want)
        except Exception as e:
            fails = [f"decoder raised: {e}"]
            got = None
        if fails:
            failed += 1
            print(f"FAIL synthetic/{name}")
            for msg in fails:
                print(f"     - {msg}")
        elif args.verbose:
            print(f"  [PASS] synthetic/{name}: {got['summary']}")

    for name, hexstr, want_str, want_reason in SYNTHETIC_FIELDS:
        total += 1
        try:
            fld = backend.decode(hexstr)["frame"].get("field") or {}
            fails = []
            if fld.get("str") != want_str:
                fails.append(f"field {fld.get('str')!r} != {want_str!r}")
            if want_reason not in (fld.get("malformed") or ""):
                fails.append(f"malformed {fld.get('malformed')!r} lacks {want_reason!r}")
        except Exception as e:
            fails = [f"decoder raised: {e}"]
        if fails:
            failed += 1
            print(f"FAIL synthetic/{name}")
            for msg in fails:
                print(f"     - {msg}")

    # A rendering expectation that never ran is a deleted assertion wearing a
    # green tick — the vector it names was renamed, moved or removed.
    unmatched = sorted(set(VECTOR_RENDERINGS) - rendered)
    if unmatched:
        failed += 1
        print("FAIL rendering expectations that matched no vector:")
        for key in unmatched:
            print(f"     - {key}")

    print(f"\n{total - failed}/{total} vectors passed"
          + (f", {failed} FAILED" if failed else " — all green"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
