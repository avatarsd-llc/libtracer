#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Fail a moved instruction pin that comes with no measured-code change (#3559).

`cpp/bench/instr_pins.json` is how an intended instruction cost is accepted: the PR that adds
the instructions raises that row's pin in the same diff, says why in the PR body, and the
reviewer judges it. A re-pin is the only way a pin moves, so a diff that adds or raises a pin
must also change measured code: a file under one of the source trees `perf.yml`'s
pull-request path filter enrols (`cpp/core/**`, `cpp/links/**`, ...), compiled code only
(C/C++ sources and headers, CMake). Deleting a pin, or lowering one, needs no code change:
that is the cleanup after the cost landed. Every pin must carry a reason.

Usage::

  tools/check_instr_pins.py                        # origin/main...HEAD
  tools/check_instr_pins.py --base <ref> --head <ref>
"""
import argparse
import json
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parents[1]
PINS = "cpp/bench/instr_pins.json"
PERF_WORKFLOW = ".github/workflows/perf.yml"
COMPILED = (".c", ".cc", ".cpp", ".h", ".hh", ".hpp", ".cmake")


def measured_trees(workflow_text: str) -> list[str]:
    """@brief The `cpp/` trees perf.yml's pull_request path filter enrols, as `cpp/x/`."""
    out, section = [], None
    for line in workflow_text.splitlines():
        s = line.strip()
        if line and not line[0].isspace():
            section = None
        if s in ("pull_request:", "push:", "schedule:"):
            section = s[:-1]
        elif section == "pull_request" and s.startswith("- "):
            g = s[2:].split("#")[0].strip().strip("'\"")
            if g.startswith("cpp/") and g.endswith("/**"):
                out.append(g[:-2])
    return out


def is_measured(path: str, trees: list[str]) -> bool:
    name = path.rsplit("/", 1)[-1]
    return any(path.startswith(t) for t in trees) and (
        name.endswith(COMPILED) or name == "CMakeLists.txt")


def moved_up(old: dict, new: dict) -> list[str]:
    """@brief The rows whose pin @p new adds or raises against @p old."""
    o, n = old.get("rows", {}), new.get("rows", {})
    return sorted(k for k, v in n.items()
                  if k not in o or float(v["ratio"]) > float(o[k]["ratio"]))


def problems(old: dict, new: dict, changed: list[str], trees: list[str]) -> list[str]:
    """@brief Every reason this diff's pin file is refused; empty when it is accepted."""
    out = [f"{PINS}: pin {k!r} carries no reason" for k, v in new.get("rows", {}).items()
           if not str(v.get("reason", "")).strip()]
    up = moved_up(old, new)
    if up and not any(is_measured(p, trees) for p in changed):
        out.append(f"{PINS}: pin(s) {', '.join(up)} added or raised with no measured-code "
                   f"change in the same diff; a pin moves only by a re-pin, in the PR that "
                   f"adds the instructions (compiled code under {', '.join(trees)})")
    return out


def git(*args: str) -> str:
    return subprocess.run(["git", *args], cwd=REPO, check=True, capture_output=True,
                          text=True).stdout


def load_at(ref: str) -> dict:
    try:
        return json.loads(git("show", f"{ref}:{PINS}"))
    except subprocess.CalledProcessError:
        return {}  # the file is new in this diff


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--base", default="origin/main")
    ap.add_argument("--head", default="HEAD")
    a = ap.parse_args(argv)
    changed = git("diff", "--name-only", f"{a.base}...{a.head}").split()
    if PINS not in changed:
        print(f"ok: {PINS} unchanged")
        return 0
    trees = measured_trees((REPO / PERF_WORKFLOW).read_text())
    bad = problems(load_at(a.base), load_at(a.head), changed, trees)
    for b in bad:
        print(f"::error::{b}")
    if not bad:
        print(f"ok: {PINS} moved with measured code ({', '.join(moved_up(load_at(a.base), load_at(a.head))) or 'only lowered or deleted'})")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
