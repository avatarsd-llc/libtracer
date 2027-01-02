#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Tests for the `reviewable` workflow's verdict (`.github/workflows/reviewable.yml`).

The script is taken out of the workflow file and run under bash with a stub `gh` first on
PATH. The stub serves one green, unlabelled pull request plus the check runs and workflow
runs a test gives it, applies `--jq` with the real jq, and records every `gh pr edit`.
Each test asks one question: is the head labelled? Needs bash and jq, as the workflow does.

Run with ``python3 -m unittest discover -s tools/tests``.
"""
import json
import os
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path

WORKFLOW = Path(__file__).resolve().parents[2] / ".github/workflows/reviewable.yml"
SHA = "a" * 40
SELF_RUN = 900  # the evaluating run of `reviewable` itself

STUB = f"""#!{sys.executable}
import json, os, pathlib, subprocess, sys
root, args = pathlib.Path(os.environ["STUB"]), sys.argv[1:]
if args[:2] == ["pr", "edit"]:
    with open(root / "edits", "a") as f:
        f.write(" ".join(args[5:]) + "\\n")
    sys.exit(0)
url = "pr view" if args[:2] == ["pr", "view"] else next(a for a in args[1:] if a[:6] == "repos/")
table = json.loads((root / "answers.json").read_text())
key, answer = next((k, v) for k, v in table if k in url)
if isinstance(answer, dict):  # {{"seq": [...]}}: the n-th request gets the n-th answer, then the last
    count = root / ("count-" + "".join(c if c.isalnum() else "_" for c in key))
    n = int(count.read_text()) if count.exists() else 0
    count.write_text(str(n + 1))
    answer = answer["seq"][min(n, len(answer["seq"]) - 1)]
if answer is None:
    sys.exit("stub gh: HTTP 502")
expr = next((args[i + 1] for i, a in enumerate(args) if a in ("--jq", "-q")), None)
for page in answer:
    if expr is None:
        print(json.dumps(page))
    else:
        subprocess.run(["jq", "-r", expr], input=json.dumps(page), text=True, check=True)
"""


def script() -> str:
    """@brief The workflow's one `run: |` block, dedented."""
    lines = WORKFLOW.read_text(encoding="utf-8").splitlines()
    (at,) = [i for i, line in enumerate(lines) if line.strip() == "run: |"]
    indent = len(lines[at]) - len(lines[at].lstrip())
    body = []
    for line in lines[at + 1:]:
        if line.strip() and len(line) - len(line.lstrip()) <= indent:
            break
        body.append(line)
    return textwrap.dedent("\n".join(body))


def wf_run(run: int, workflow: int = 1, event: str = "pull_request",
           conclusion: str | None = "success", branch: str = "topic",
           path: str = ".github/workflows/ci.yml", status: str | None = None) -> dict:
    """@brief One entry of `actions/runs?head_sha=`; @p conclusion None is still running."""
    return {"id": run, "workflow_id": workflow, "event": event, "conclusion": conclusion,
            "status": status or ("completed" if conclusion else "in_progress"),
            "head_branch": branch, "head_repository": {"id": 7}, "path": path}


def ours(run: int, status: str = "completed") -> dict:
    """@brief A run of reviewable.yml itself on the head (a `ready_for_review` one)."""
    return wf_run(run, workflow=99, path=".github/workflows/reviewable.yml", status=status,
                  conclusion="success" if status == "completed" else None)


def check(name: str, run: int, conclusion: str | None, start: int = 0) -> dict:
    """@brief One entry of `check-runs`; @p conclusion None is still running, @p run 0 is no
    Actions run at all; @p start is the second it started."""
    url = f"https://github.com/o/r/actions/runs/{run}/job/1" if run else "https://example.org/1"
    return {"name": name, "status": "completed" if conclusion else "in_progress",
            "conclusion": conclusion, "details_url": url,
            "started_at": f"2026-12-29T21:10:{start or run % 60:02d}Z"}


class ReviewableTest(unittest.TestCase):
    """@brief Which check runs decide the label."""

    def evaluate(self, runs, checks, runs_fail=False, polls=1, heads=None):
        """@brief Run the script for a completed CI run; returns (process, `gh pr edit` lines).

        @p runs and @p checks are each one list, or a list of lists served one per poll; @p polls
        is WAIT_POLLS; @p heads, when given, is the head each `pr view` answers in turn."""
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "bin").mkdir()
            gh = root / "bin/gh"
            gh.write_text(STUB)
            gh.chmod(0o755)
            # The first key found in the request's URL answers it, one JSON page per element.
            # Check runs and workflow runs come one per page, so pagination is always exercised.
            (root / "answers.json").write_text(json.dumps([
                ("pr view", {"seq": [[{"headRefOid": h, "isDraft": False, "labels": []}]
                                     for h in heads or [SHA]]}),
                (f"commits/{SHA}/pulls", [[{"number": 5, "state": "open", "head": {"sha": SHA}}]]),
                (f"commits/{SHA}/check-runs",
                 {"seq": [[{"check_runs": [c]} for c in poll]
                          for poll in (checks if checks and isinstance(checks[0], list)
                                       else [checks])]}),
                ("actions/runs?", None if runs_fail else runs if isinstance(runs, dict) else
                 {"seq": [[{"workflow_runs": [r]} for r in poll]
                          for poll in (runs if runs and isinstance(runs[0], list) else [runs])]}),
            ]))
            proc = subprocess.run(
                ["bash", "-c", script()], text=True, capture_output=True, check=False,
                env={"PATH": f"{root / 'bin'}:{os.environ['PATH']}", "STUB": tmp,
                     "REPO": "o/r", "LABEL": "reviewable", "RUNFILE": str(root / "runs.json"),
                     "EVENT": "workflow_run", "ACTION": "completed", "WR_SHA": SHA,
                     "PR_NUM": "", "PR_SHA": "", "GITHUB_RUN_ID": str(SELF_RUN),
                     "WAIT_POLLS": str(polls), "FAST_POLLS": "1", "POLL_SECONDS": "0",
                     "LATE_POLL_SECONDS": "0", "RETRY_SECONDS": "0"})
            edits = root / "edits"
            return proc, edits.read_text().splitlines() if edits.exists() else []

    def assert_labelled(self, want, runs, checks):
        """@brief The script succeeds and labels the head exactly when @p want."""
        proc, edits = self.evaluate(runs, checks)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, ["--add-label reviewable"] if want else [], proc.stdout)

    def test_a_green_head_is_labelled(self):
        self.assert_labelled(True, [wf_run(1)], [check("build", 1, "success"),
                                                 check("label", SELF_RUN, None)])

    def test_a_failure_is_not_labelled(self):
        self.assert_labelled(False, [wf_run(1)], [check("build", 1, "failure")])

    # Modelled on the two `docs` runs GitHub recorded on head b7c1c195: names, conclusions, order.
    DOCS_CANCELLED = [check("changes", 1, "cancelled", 10), check("docs-build", 1, "cancelled", 11),
                      check("deploy", 1, "cancelled", 11), check("build", 1, "failure", 13)]
    DOCS_PASSED = [check("changes", 2, "success", 17), check("docs-build", 2, "success", 20),
                   check("deploy", 2, "skipped", 22), check("build", 2, "success", 23)]

    def test_a_superseded_cancelled_run_is_ignored(self):
        self.assert_labelled(True, [wf_run(2), wf_run(1, conclusion="cancelled")],
                             self.DOCS_PASSED + self.DOCS_CANCELLED)

    def test_a_cancelled_run_alone_is_red(self):
        self.assert_labelled(False, [wf_run(1, conclusion="cancelled")], self.DOCS_CANCELLED)

    def test_a_newer_cancelled_run_supersedes_a_pass(self):
        later = [dict(c, started_at="2026-12-29T21:10:40Z") for c in self.DOCS_CANCELLED]
        for c in later:
            c["details_url"] = c["details_url"].replace("runs/1/", "runs/3/")
        self.assert_labelled(False, [wf_run(3, conclusion="cancelled"), wf_run(2)],
                             later + self.DOCS_PASSED)

    def test_a_newer_run_still_going_is_waited_for(self):
        self.assert_labelled(False, [wf_run(2, conclusion=None), wf_run(1)],
                             [check("build", 2, None), check("build", 1, "success")])

    def test_a_check_still_going_is_waited_for_then_labelled(self):
        """@brief The one trigger is core-ci completing; a later workflow is polled for (#3745)."""
        proc, edits = self.evaluate([wf_run(1), wf_run(2)],
                                    [[check("build-test", 1, "success"), check("build", 2, None)],
                                     [check("build-test", 1, "success"), check("build", 2, "success")]],
                                    polls=3)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, ["--add-label reviewable"], proc.stdout)

    def test_a_head_that_moves_while_waiting_is_not_labelled(self):
        proc, edits = self.evaluate([wf_run(1)], [check("build", 1, None)], polls=3,
                                    heads=[SHA, "b" * 40])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, [], proc.stdout)
        self.assertIn("while waiting", proc.stdout)

    def test_the_wait_is_bounded(self):
        proc, edits = self.evaluate([wf_run(1)], [check("build", 1, None)], polls=2)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, [], proc.stdout)
        self.assertIn("after 2 poll(s)", proc.stdout)

    def test_a_workflow_run_with_no_check_run_yet_is_waited_for(self):
        """@brief `build` behind `docs-build` has no check run until docs-build ends."""
        proc, edits = self.evaluate([wf_run(1), wf_run(2, conclusion=None)],
                                    [check("build-test", 1, "success"),
                                     check("docs-build", 2, "success")], polls=2)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, [], proc.stdout)
        self.assertIn("1 workflow run(s) still in flight after 2 poll(s)", proc.stdout)

    def test_the_workflow_runs_are_reread_each_poll(self):
        proc, edits = self.evaluate([[wf_run(1), wf_run(2, conclusion=None)],
                                     [wf_run(1), wf_run(2)]],
                                    [[check("build-test", 1, "success"), check("docs-build", 2, "success")],
                                     [check("build-test", 1, "success"), check("docs-build", 2, "success"),
                                      check("build", 2, "success")]], polls=3)
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, ["--add-label reviewable"], proc.stdout)

    def test_a_queued_run_of_this_workflow_is_not_waited_for(self):
        self.assert_labelled(True, [wf_run(1), ours(901, status="queued")],
                             [check("build", 1, "success")])

    def test_a_failed_check_of_this_workflow_is_excluded(self):
        self.assert_labelled(True, [wf_run(1), ours(902)],
                             [check("build", 1, "success"), check("label", 902, "failure")])

    def test_a_run_that_never_started_is_red(self):
        self.assert_labelled(False, [wf_run(1), wf_run(2, workflow=2, conclusion="startup_failure")],
                             [check("build", 1, "success")])

    def test_a_run_that_never_started_is_superseded_by_a_later_run(self):
        self.assert_labelled(True, [wf_run(1), wf_run(2, workflow=2, conclusion="startup_failure"),
                                    wf_run(3, workflow=2)],
                             [check("build", 1, "success"), check("lint", 3, "success")])

    def test_the_head_is_reread_before_the_label_is_added(self):
        proc, edits = self.evaluate([wf_run(1)], [check("build", 1, "success")],
                                    heads=[SHA, "b" * 40])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, [], proc.stdout)

    def test_the_wait_covers_the_docs_chain(self):
        """@brief WAIT_POLLS x POLL_SECONDS covers docs.yml's changes -> docs-build -> build
        ceilings, and the job's timeout covers the wait (header, ONE RUN PER PUSH)."""
        import re
        docs = (WORKFLOW.parent / "docs.yml").read_text(encoding="utf-8")
        chain = 0
        for job in ("changes", "docs-build", "build-required"):
            body = re.search(rf"^  {job}:\n((?:    .*\n|\s*\n)*)", docs, re.M).group(1)
            chain += int(re.search(r"^    timeout-minutes: (\d+)", body, re.M).group(1))
        text = WORKFLOW.read_text(encoding="utf-8")
        env = {k: int(re.search(rf'^\s+{k}: "(\d+)"', text, re.M).group(1))
               for k in ("WAIT_POLLS", "FAST_POLLS", "POLL_SECONDS", "LATE_POLL_SECONDS")}
        timeout = int(re.search(r"^    timeout-minutes: (\d+)", text, re.M).group(1))
        # A sleep follows every poll but the last; poll n sleeps POLL_SECONDS up to
        # FAST_POLLS, LATE_POLL_SECONDS after.
        waited = sum(env["POLL_SECONDS"] if n <= env["FAST_POLLS"] else env["LATE_POLL_SECONDS"]
                     for n in range(1, env["WAIT_POLLS"]))
        self.assertGreaterEqual(waited, chain * 60, f"docs chain is {chain} min")
        self.assertGreaterEqual(timeout * 60, waited + 600)

    def test_a_path_that_only_starts_like_this_workflow_is_not_ours(self):
        """@brief The path is compared whole, after its `@ref` suffix is stripped."""
        self.assert_labelled(False, [wf_run(1), wf_run(903, path=".github/workflows/reviewable.yml.evil")],
                             [check("build", 1, "success"), check("evil", 903, "failure")])
        self.assert_labelled(True, [wf_run(1), wf_run(904, path=".github/workflows/reviewable.yml@refs/pull/5/merge",
                                                      conclusion=None)],
                             [check("build", 1, "success")])

    def test_a_failed_call_is_retried_once(self):
        proc, edits = self.evaluate({"seq": [None, [{"workflow_runs": [wf_run(1)]}]]},
                                    [check("build", 1, "success")])
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(edits, ["--add-label reviewable"], proc.stdout)
        self.assertIn("retrying once", proc.stderr)

    def test_a_cancelled_check_its_replacement_never_ran_is_red(self):
        self.assert_labelled(False, [wf_run(2), wf_run(1, conclusion="cancelled")],
                             [check("build", 2, "success"), check("extra", 1, "cancelled")])

    def test_the_same_name_elsewhere_supersedes_nothing(self):
        """@brief A later pass hides a failure only within one workflow, event and branch."""
        for what, other in (("workflow", {"workflow": 2}), ("event", {"event": "workflow_dispatch"}),
                            ("branch", {"branch": "twin"})):
            with self.subTest(other=what):
                self.assert_labelled(False, [wf_run(2, **other), wf_run(1, conclusion="failure")],
                                     [check("changes", 2, "success"), check("changes", 1, "failure")])

    def test_matrix_legs_sharing_a_name_all_count(self):
        self.assert_labelled(False, [wf_run(1, conclusion="failure")],
                             [check("leg", 1, "failure", 1), check("leg", 1, "success", 2)])

    def test_a_skip_never_hides_a_failure(self):
        """@brief A run started by an unrelated label skips the job that failed."""
        self.assert_labelled(False, [wf_run(2), wf_run(1, conclusion="failure")],
                             [check("bench", 2, "skipped"), check("bench", 1, "failure")])

    def test_a_run_that_skipped_everything_supersedes_nothing(self):
        self.assert_labelled(False, [wf_run(2, conclusion="skipped"),
                                     wf_run(1, conclusion="cancelled")],
                             [check("bench", 2, "skipped"), check("bench", 1, "cancelled")])

    def test_a_rerun_of_the_older_run_still_counts(self):
        self.assert_labelled(False, [wf_run(2), wf_run(1, conclusion="failure")],
                             [check("build", 2, "success", 2), check("build", 1, "failure", 50)])

    def test_a_check_outside_actions_is_never_superseded(self):
        self.assert_labelled(False, [wf_run(2)],
                             [check("scan", 2, "success", 9), check("scan", 0, "failure", 1)])

    def test_a_failed_listing_of_the_runs_labels_nothing(self):
        proc, edits = self.evaluate([], [check("build", 1, "success")], runs_fail=True)
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(edits, [])


if __name__ == "__main__":
    unittest.main()
