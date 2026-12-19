#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Refuse a decision cited by a bare number in tracked text (#3198).

WHY THIS EXISTS. A sentence such as "waived under ruling 131" points at a numbered
decision a reader outside the project cannot look up. #3198 stripped every such number;
this gate keeps the next one from landing.

WHAT IT FLAGS. `ruling N`, `rulings N` or `Ruling N` (N a digit) in any tracked text
file, unless a public anchor directly precedes it, so the reader knows whose numbered
ruling it is:

- an issue or pull request, `#NNNN` (also as a Markdown link, `[#NNNN](...)`);
- an RFC, `RFC-NNNN`, optionally followed by a section, `RFC-0028 §11`;
- an ADR, `ADR-NNNN`, likewise;
- a section of the document itself, `§11 ruling 3`.

An RFC under `docs/spec/rfcs/` numbers its own rulings and cites them bare ("ruling 2"),
so a bare number there is that RFC's own and passes, except after "maintainer" (either
case): a maintainer ruling is cited by its date ("maintainer ruling 2026-10-07"), never a
number.

Usage:
    python3 tools/check_private_rulings.py      # gate (exit 1 on a hit)
"""
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

RULING_RE = re.compile(r"\b(?P<lead>[Mm]aintainer\s+)?[Rr]ulings?\s+(?!\d{4}-\d\d-\d\d)\d")
"""@brief A ruling cited by number, not by date; `lead` is set when "maintainer" precedes it."""

WRAP_RE = re.compile(r"\n[ \t]*(?:\*|//|#|>)?(?=\s)")
"""@brief A line break and the comment leader of the next line, so an anchor wrapped onto
the line before its ruling still counts as directly preceding it."""

ANCHOR_RE = re.compile(
    r"(?:#\d+|(?:RFC|ADR)-\d+|§[\w.\-–]+)"  # the anchor itself
    r"(?:\]\([^)\s]*\))?"  # an optional Markdown link target closing it
    r"(?:\s+§[\w.\-–]+)?"  # an optional section after an RFC or ADR
    r"\s+$"
)
"""@brief A public anchor ending right before the ruling (matched against the text before it)."""

OWN_RULINGS = ("docs/spec/rfcs/",)
"""@brief Trees whose documents number their own rulings and may cite them bare."""


def hits_in(rel: str, text: str) -> list:
    """Every `(line number, line)` in @p text that cites a ruling by an unanchored number."""
    own = rel.startswith(OWN_RULINGS)
    lines = text.split("\n")
    out = []
    for m in RULING_RE.finditer(text):
        before = WRAP_RE.sub(" ", text[max(0, m.start() - 200) : m.start()])
        if m.group("lead") is None and (own or ANCHOR_RE.search(before)):
            continue
        no = text.count("\n", 0, m.start()) + 1
        if not out or out[-1][0] != no:
            out.append((no, lines[no - 1].strip()))
    return out


def tracked_text_files() -> list:
    """Repo-relative paths of every tracked file that decodes as UTF-8 text."""
    names = subprocess.run(
        ["git", "-C", str(REPO), "ls-files", "-z"], capture_output=True, check=True
    ).stdout.split(b"\0")
    out = []
    for raw in names:
        if not raw:
            continue
        rel = raw.decode()
        path = REPO / rel
        if not path.is_file():
            continue
        data = path.read_bytes()
        if b"\0" in data:
            continue
        try:
            out.append((rel, data.decode("utf-8")))
        except UnicodeDecodeError:
            continue
    return out


def main() -> int:
    """Scan the tree; print each hit and return 1 if there is any."""
    bad = 0
    for rel, text in tracked_text_files():
        if rel == "tools/check_private_rulings.py" or rel.startswith("tools/tests/test_check_private_rulings"):
            continue  # the gate and its tests spell the forms they refuse
        for no, line in hits_in(rel, text):
            print(f"{rel}:{no}: decision cited by a private number: {line[:160]}")
            bad += 1
    if bad:
        print(
            f"\n{bad} hit(s). Drop the number, cite a dated maintainer ruling, or anchor it "
            "to the issue, RFC or ADR whose numbered ruling it is (#NNNN ruling N).",
            file=sys.stderr,
        )
        return 1
    print("private rulings: no decision is cited by a private number")
    return 0


if __name__ == "__main__":
    sys.exit(main())
