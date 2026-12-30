#!/usr/bin/env python3
"""@file ratchet_issue.py
@brief One tracking issue per row the no-pullback ratchet failed on instructions (#3559).

The ratchet (`perf.yml`, job `ratchet`) stays at the advisory tier, but a row that regressed on
instructions per operation turns its run red and is tracked: this script opens ONE issue per
row, titled exactly `perf ratchet: <row> instructions`, or, when an open issue with that exact
title exists, appends a comment to it with the run and the numbers. The title is the dedupe
key, so three nightly replicas and every later run that sees the same regression add comments
to one issue instead of opening more.

The file carries the run's verdict. Issues are filed on a FAIL only. An INCONCLUSIVE run files
and closes nothing, says so in the run summary, and is red: a green run is the next ratchet
baseline (ratchet_baseline.py takes successful runs only), and an unjudged one must not be.
The first PASS closes every open tracking issue, with the run link: the baseline advances only
on a green run, so a PASS means each regressed row was fixed, or its cost accepted by a re-pin
(`instr_pins.json`) that has landed. A PASS against the first-parent fallback (no benched
ancestor found, `RATCHET_FALLBACK` set) closes nothing, since commits before it were compared
nowhere, and is red while a tracking issue is open, so it never becomes the baseline.

  ratchet_issue.py REGRESSIONS.json   # perf_gate.py --regressions-out; needs GH_TOKEN and
                                      # GITHUB_REPOSITORY, GITHUB_SERVER_URL, GITHUB_RUN_ID, GITHUB_SHA

Exits 1 when the run FAILed on a regressed row (after filing), was INCONCLUSIVE, or passed
against the fallback with a tracking issue open; else 0.
"""
from __future__ import annotations

import json
import os
import pathlib
import subprocess
import sys

TITLE = "perf ratchet: {row} instructions"
PREFIX, SUFFIX = TITLE.split("{row}")


def title(row: str) -> str:
    """@brief The exact title, and dedupe key, of row @p row's tracking issue."""
    return TITLE.format(row=row)


def numbers(r: dict, run_url: str, sha: str) -> str:
    """@brief The neutral record of one regressed row in one run."""
    ci = f", 95% CI [{r['ci'][0]:.4f}..{r['ci'][1]:.4f}]" if r.get("ci") else ""
    return (f"Run: {run_url}\n"
            f"Commit: `{sha}`\n\n"
            f"| row | instructions/op (HEAD) | instructions/op (baseline) | ratio | threshold |\n"
            f"|---|---:|---:|---:|---:|\n"
            f"| `{r['row']}` | {r['cand']:,.3f} | {r['base']:,.3f} | x{r['ratio']:.4f}{ci} "
            f"| x{r['factor']:.4f} ({r['source']}) |\n")


def plan(regressions: list[dict], open_issues: list[dict], run_url: str,
         sha: str) -> list[tuple]:
    """@brief The actions for this run: ("comment", number, body) on the open issue whose title
    is exactly the row's, else ("create", title, body); one action per distinct row."""
    by_title = {}
    for i in sorted(open_issues, key=lambda i: i["number"]):  # the oldest wins a duplicate
        by_title.setdefault(i["title"], i["number"])
    out, seen = [], set()
    for r in regressions:
        t = title(r["row"])
        if t in seen:
            continue
        seen.add(t)
        text = numbers(r, run_url, sha)
        if t in by_title:
            out.append(("comment", by_title[t], text))
        else:
            out.append(("create", t, (
                f"The no-pullback ratchet (`perf.yml`, job `ratchet`) measured more user-mode "
                f"instructions per operation on `{r['row']}` than on the last benched commit, "
                f"past the row's threshold. Later runs that see the same regression add a "
                f"comment here.\n\n" + text)))
    return out


def to_close(open_issues: list[dict]) -> list[int]:
    """@brief The open tracking issues a PASS closes: every title of the exact form."""
    return sorted(i["number"] for i in open_issues
                  if i["title"].startswith(PREFIX) and i["title"].endswith(SUFFIX)
                  and len(i["title"]) > len(PREFIX) + len(SUFFIX))


def summary(text: str) -> None:
    path = os.environ.get("GITHUB_STEP_SUMMARY")
    if path:
        with open(path, "a") as f:
            f.write(text + "\n")
    print(text)


def gh(*args: str) -> str:
    return subprocess.run(["gh", *args], check=True, capture_output=True, text=True).stdout


def main(argv: list[str]) -> int:
    got = json.loads(pathlib.Path(argv[1]).read_text())
    verdict, regs = got["verdict"], got["rows"]
    if verdict == "INCONCLUSIVE":
        summary("ratchet: INCONCLUSIVE, no row judged; no tracking issue filed or closed. The "
                "run is red so that it never becomes the next ratchet baseline.")
        return 1
    if verdict == "FAIL" and not regs:
        summary("ratchet: FAIL on something other than instructions; no tracking issue filed")
        return 0
    repo = os.environ["GITHUB_REPOSITORY"]
    run_url = (f"{os.environ.get('GITHUB_SERVER_URL', 'https://github.com')}/{repo}/actions/"
               f"runs/{os.environ.get('GITHUB_RUN_ID', '?')}")
    found = json.loads(gh("issue", "list", "--repo", repo, "--state", "open", "--limit", "500",
                          "--search", '"perf ratchet:" in:title', "--json", "number,title"))
    if verdict == "PASS" and os.environ.get("RATCHET_FALLBACK"):
        # Commits before the fallback were compared nowhere, so nothing is closed; and with a
        # regression still open the run is red, so it never becomes the next baseline from
        # which an ordinary PASS would close that issue unjudged.
        still = to_close(found)
        summary("ratchet: PASS against the first-parent fallback; commits before it were "
                "compared nowhere, so no tracking issue is closed"
                + (f"; {len(still)} still open, so this run is red" if still else ""))
        return 1 if still else 0
    if verdict == "PASS":
        for n in to_close(found):
            gh("issue", "close", str(n), "--repo", repo, "--comment",
               f"The ratchet passed at `{os.environ.get('GITHUB_SHA', '?')}` ({run_url}): the "
               f"row is back within its threshold, or its cost was accepted by a re-pin.")
            print(f"ratchet: closed #{n}")
        summary("ratchet: PASS on instructions")
        return 0
    for act in plan(regs, found, run_url, os.environ.get("GITHUB_SHA", "?")):
        if act[0] == "comment":
            gh("issue", "comment", str(act[1]), "--repo", repo, "--body", act[2])
            print(f"ratchet: commented on #{act[1]} ({title_of(act, found)})")
        else:
            url = gh("issue", "create", "--repo", repo, "--title", act[1], "--body", act[2])
            print(f"ratchet: opened {url.strip()} ({act[1]})")
    print(f"::error::{len(regs)} row(s) regressed on instructions per op against the last "
          f"benched commit; tracked in one issue per row")
    return 1


def title_of(act: tuple, found: list[dict]) -> str:
    return next((i["title"] for i in found if i["number"] == act[1]), "?")


if __name__ == "__main__":
    sys.exit(main(sys.argv))
