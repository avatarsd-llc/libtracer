#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for the #1538 / #2343 runner workspace gate.

`tools/check_ci_workspace_cleanup.py` is a gate whose whole value is that it goes
RED on the shapes that actually occurred. Two of thirteen self-hosted container
jobs had silently lost the cleanup step, and one of the two is what left 129
root-owned paths under `cpp/core/build-minimal` and took `perf-local / bench-local`
red on 2026-08-23. A gate that only ever runs against a tree it already passes is
indistinguishable from a gate that reads nothing, so each arm below drives it over
a synthetic workflow directory built to exhibit one failure:

* the missing step — the real defect;
* the step present but NOT last, so a later step can re-dirty what it handed back;
* `if: success()` instead of `always()`, i.e. a cleanup that skips exactly the
  failed/cancelled runs that leave the most wreckage;
* a drifted command (the pre-#1538 spelling, which never covered `$RUNNER_TEMP`);
* (#2343) the space check missing, not first, or drifted, which is how a full
  runner tmpfs came to read as a test failure;
* (#2972) the space check waits before it fails, and `--apply` regenerates every copy;
* the negative controls: a compliant self-hosted job passes, a self-hosted job
  without a container is policed for both steps but not for checkout's
  credentials, and a hosted job is not policed at all.

Run with ``python3 -m unittest discover -s tools/tests``.
"""
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(REPO, "tools"))

import check_ci_workspace_cleanup as gate  # noqa: E402

SELF_HOSTED = (
    "${{ (github.repository == 'avatarsd-llc/libtracer') && "
    "fromJSON('[\"self-hosted\",\"ci-local\"]') || 'ubuntu-24.04' }}"
)

SPACE = f"""      - name: {gate.SPACE_NAME}
        run: {gate.SPACE_RUN}
"""

CLEANUP = f"""      - name: {gate.STEP_NAME}
        if: {gate.STEP_IF}
        run: {gate.STEP_RUN}
"""

CHECKOUT = f"""      - uses: actions/checkout@v4
        with:
          {gate.CHECKOUT_WITH[0]}: {gate.CHECKOUT_WITH[1]}
"""


def workflow(runs_on: str, container: str | None, steps: str) -> str:
    """@brief Render a one-job workflow file with the given routing and steps."""
    body = f"""name: fixture
on: [push]
jobs:
  the-job:
    runs-on: {runs_on}
"""
    if container is not None:
        body += f"    container: {container}\n"
    return body + "    steps:\n" + SPACE + steps


class GateArms(unittest.TestCase):
    """One synthetic workflow directory per arm; each asserts the verdict AND its reason."""

    def _findings(self, text: str) -> list[str]:
        """@brief Run the gate over a temporary workflow dir holding exactly `text`."""
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "fixture.yml"
            path.write_text(text, encoding="utf-8")
            return [message for _, message in gate.check(Path(tmp))]

    def test_compliant_job_passes(self):
        """The positive control: without it a always-red gate would pass every arm below."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", "      - run: make\n" + CLEANUP)
        self.assertEqual(self._findings(text), [])

    def test_plain_self_hosted_list_form_is_also_policed(self):
        """`runs-on: [self-hosted, bench-local]` is the other spelling of the same pool."""
        text = workflow("[self-hosted, ci-local]", "ubuntu:24.04", "      - run: make\n")
        self.assertEqual(len(self._findings(text)), 1)

    def test_missing_step_is_red(self):
        """The 2026-08-23 defect itself: build-test-minimal-set had no cleanup at all."""
        findings = self._findings(workflow(SELF_HOSTED, "ubuntu:24.04", "      - run: make\n"))
        self.assertEqual(len(findings), 1)
        self.assertIn("does not END with", findings[0])

    def test_step_not_last_is_red(self):
        """A step after the cleanup can re-dirty the tree the cleanup just handed back."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", CLEANUP + "      - run: make artifacts\n")
        findings = self._findings(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("does not END with", findings[0])

    def test_success_only_cleanup_is_red(self):
        """The failed run is the one that leaves the wreckage, so `always()` is load-bearing."""
        step = CLEANUP.replace(f"if: {gate.STEP_IF}", "if: success()")
        findings = self._findings(workflow(SELF_HOSTED, "ubuntu:24.04", step))
        self.assertEqual(len(findings), 1)
        self.assertIn("always()", findings[0])

    def test_drifted_command_is_red(self):
        """The pre-#1538 spelling: the workspace only, leaving `$RUNNER_TEMP` root-owned."""
        step = CLEANUP.replace(gate.STEP_RUN, "chown -R \"$(stat -c '%u:%g' ..)\" .")
        findings = self._findings(workflow(SELF_HOSTED, "ubuntu:24.04", step))
        self.assertEqual(len(findings), 1)
        self.assertIn("drifted", findings[0])

    def test_checkout_that_persists_credentials_is_red(self):
        """The residue the cleanup step cannot reach: checkout's post step re-roots `.git/config`."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", "      - uses: actions/checkout@v4\n" + CLEANUP)
        findings = self._findings(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("persist-credentials", findings[0])

    def test_checkout_with_credentials_off_passes(self):
        """The positive control for the arm above — otherwise it would pass on any `with:` at all."""
        self.assertEqual(self._findings(workflow(SELF_HOSTED, "ubuntu:24.04", CHECKOUT + CLEANUP)), [])

    def test_checkout_with_other_settings_but_not_this_one_is_red(self):
        """`with: fetch-depth: 0` is not the setting that matters; only this one is."""
        step = "      - uses: actions/checkout@v4\n        with:\n          fetch-depth: 0\n"
        findings = self._findings(workflow(SELF_HOSTED, "ubuntu:24.04", step + CLEANUP))
        self.assertEqual(len(findings), 1)
        self.assertIn("persist-credentials", findings[0])

    def test_missing_space_check_is_red(self):
        """#2343: a job that cannot tell a full runner disk from a failing test."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", "      - run: make\n" + CLEANUP).replace(SPACE, "")
        findings = self._findings(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("does not START with", findings[0])

    def test_space_check_not_first_is_red(self):
        """After checkout is too late: checkout is the first step a full disk breaks."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", CHECKOUT + SPACE + CLEANUP).replace(SPACE, "", 1)
        findings = self._findings(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("does not START with", findings[0])

    def test_drifted_space_check_is_red(self):
        """A lowered threshold is the same step wearing the same name."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", CLEANUP).replace(str(gate.SPACE_MIN_KIB), "1048576")
        findings = self._findings(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("space check command drifted", findings[0])

    def test_space_check_waits_before_it_fails(self):
        """#2972: the check polls for the space and fails only after the last wait."""
        self.assertIn(f"sleep {gate.SPACE_WAIT_S}", gate.SPACE_RUN)
        self.assertIn(f'-le {gate.SPACE_WAIT_TRIES} ]', gate.SPACE_RUN)
        self.assertEqual(gate.SPACE_WAIT_S * gate.SPACE_WAIT_TRIES, 20 * 60)
        self.assertIn("this is not a test failure", gate.SPACE_RUN)
        self.assertNotIn(" #", gate.SPACE_RUN)  # a plain YAML scalar would end there
        self.assertNotIn(": ", gate.SPACE_RUN)  # nor parse as one

    def test_space_check_looks_where_the_job_builds(self):
        """#2983: the workspace always; with CI_BUILD_ON_DISK also the build disk, which is
        the `/ci-build` mount when it exists (a container) and `$HOME` otherwise (a host)."""
        with tempfile.TemporaryDirectory() as tmp:
            bin_dir = Path(tmp) / "bin"
            bin_dir.mkdir()
            mount = Path(tmp) / "ci-build"
            seen = Path(tmp) / "seen"
            fake_df = bin_dir / "df"
            fake_df.write_text(
                f'#!/bin/sh\necho "$2" >> "{seen}"\necho header\necho "dev 1 1 99999999 1% /"\n',
                encoding="utf-8",
            )
            fake_df.chmod(0o755)
            # The mount is a fixed path; stand a temp dir in for it so all branches run here.
            script = gate.SPACE_RUN.replace("/ci-build", str(mount))
            cases = (
                ("", False, ["/the/workspace"]),
                ("1", False, ["/the/workspace", "/the/home"]),
                ("1", True, ["/the/workspace", str(mount)]),
                ("", True, ["/the/workspace"]),
            )
            for flag, mounted, expected in cases:
                with self.subTest(flag=flag, mounted=mounted):
                    if mounted:
                        mount.mkdir(exist_ok=True)
                    elif mount.exists():
                        mount.rmdir()
                    seen.unlink(missing_ok=True)
                    env = {
                        "PATH": f"{bin_dir}:/usr/bin:/bin",
                        "GITHUB_WORKSPACE": "/the/workspace",
                        "HOME": "/the/home",
                        "CI_BUILD_ON_DISK": flag,
                    }
                    subprocess.run(["sh", "-c", script], env=env, check=True, timeout=10)
                    self.assertEqual(seen.read_text(encoding="utf-8").split(), expected)

    def test_apply_rewrites_a_drifted_space_check(self):
        """#2972: `--apply` regenerates the step from SPACE_RUN, leaving its comment alone."""
        text = workflow(SELF_HOSTED, "ubuntu:24.04", CLEANUP).replace(
            f"        run: {gate.SPACE_RUN}\n",
            "        # a comment the rewrite keeps\n        run: echo stale\n",
        )
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "fixture.yml"
            path.write_text(text, encoding="utf-8")
            self.assertEqual(len(gate.check(Path(tmp))), 1)
            self.assertEqual(gate.apply(Path(tmp)), [path])
            self.assertEqual(gate.check(Path(tmp)), [])
            self.assertIn("# a comment the rewrite keeps", path.read_text(encoding="utf-8"))
            self.assertEqual(gate.apply(Path(tmp)), [])  # idempotent

    def test_reader_folds_a_folded_block_scalar(self):
        """A `run: >-` block reads as its lines joined by spaces, as YAML folds it; a blank
        line inside it records the `None` sentinel instead of a guess."""
        steps = "      - name: folded\n        run: >-\n          echo one\n          two\n\n      - run: x\n"
        job = gate.parse_workflow(workflow(SELF_HOSTED, None, steps))["the-job"]
        self.assertEqual(job["steps"][1]["run"], "echo one two")
        self.assertEqual(job["steps"][2]["run"], "x")
        gapped = steps.replace("          two\n", "\n          two\n")
        job = gate.parse_workflow(workflow(SELF_HOSTED, None, gapped))["the-job"]
        self.assertIsNone(job["steps"][1]["run"])

    def test_reader_records_a_flow_mapping_with_as_the_sentinel(self):
        """`with: {a: b}` is not parsed; it reads as `None`, never as its raw text."""
        steps = "      - uses: actions/upload-artifact@v4\n        with: {name: x, path: y}\n"
        job = gate.parse_workflow(workflow(SELF_HOSTED, None, steps))["the-job"]
        self.assertIsNone(job["steps"][1]["with"])

    def test_hosted_container_job_is_not_policed(self):
        """A hosted VM's disk is discarded with the VM; nothing survives to break."""
        text = workflow("ubuntu-24.04", "ubuntu:24.04", "      - run: make\n")
        self.assertEqual(self._findings(text), [])

    def test_self_hosted_without_container_is_policed_for_both_steps(self):
        """#2343: a host job's build trees fill the shared tmpfs just the same."""
        text = workflow("[self-hosted, bench-local]", None, "      - run: make\n")
        findings = self._findings(text)
        self.assertEqual(len(findings), 1)
        self.assertIn("does not END with", findings[0])

    def test_self_hosted_without_container_may_persist_credentials(self):
        """Outside a container the post step runs as the runner user, so `.git/config` stays its own."""
        text = workflow("[self-hosted, bench-local]", None, "      - uses: actions/checkout@v4\n" + CLEANUP)
        self.assertEqual(self._findings(text), [])


class RealWorkflows(unittest.TestCase):
    """The gate's subject really does exist — a sweep that inspects nothing is vacuous."""

    def test_the_tree_has_self_hosted_jobs_with_and_without_containers(self):
        jobs = [job for _, _, job in gate.qualifying_jobs()]
        self.assertTrue(any(job["container"] for job in jobs), "no self-hosted container job found")
        self.assertTrue(any(not job["container"] for job in jobs), "no self-hosted host job found")

    def test_every_with_in_the_tree_is_a_block_mapping(self):
        """The reader keeps only a block `with:`, so the tree writes no other kind.

        Bare-python and so run on every runner: the PyYAML oracle below runs only where
        PyYAML happens to be installed (a runner's tool-cache python that a docs job
        pip-installed into), which made a flow-style `with: {…}` fail intermittently.
        """
        inline = []
        for path in sorted((Path(REPO) / ".github" / "workflows").glob("*.yml")):
            for number, line in enumerate(path.read_text(encoding="utf-8").split("\n"), 1):
                key, sep, rest = line.strip().removeprefix("- ").partition(":")
                if key == "with" and sep and gate._strip_inline_comment(rest).strip():
                    inline.append(f"{path.name}:{number}")
        self.assertEqual(inline, [], "write `with:` as a block mapping, one key per line")

    def test_the_hand_rolled_reader_agrees_with_pyyaml(self):
        """The reader is hand-rolled because CI has no PyYAML; here, where PyYAML exists, it is the oracle.

        `version-consistency.yml` runs `unittest discover -s tools/tests` with no
        pattern and no pip install, so a `import yaml` in any tool under `tools/`
        fails the whole suite — which is how this gate first went red. The parser
        that replaced it reads a subset of YAML, and a subset parser is exactly the
        thing that can be quietly wrong. On a developer machine (and nowhere else)
        this arm pins it against the real parser over the REAL workflow tree: same
        job set, same step count per job, same value for every plain scalar the gate
        reads. Skipped rather than failed where PyYAML is absent — the skip is the
        environment the gate was rewritten for.
        """
        try:
            import yaml
        except ImportError:
            self.skipTest("PyYAML not installed (the environment this parser exists for)")

        workflows = Path(REPO) / ".github" / "workflows"
        mine = {}
        for path in sorted(workflows.glob("*.yml")):
            mine[path.name] = gate.parse_workflow(path.read_text(encoding="utf-8"))

        checked_jobs = 0
        for path in sorted(workflows.glob("*.yml")):
            doc = yaml.safe_load(path.read_text(encoding="utf-8")) or {}
            for name, job in (doc.get("jobs") or {}).items():
                if not isinstance(job, dict):
                    continue
                self.assertIn(name, mine[path.name], f"{path.name}: job `{name}` missed by the reader")
                got = mine[path.name][name]
                self.assertEqual(
                    job.get("container") is not None, got["container"], f"{path.name}:{name} container"
                )
                # `runs-on:` is kept as RAW text by the reader (a flow sequence stays
                # `[self-hosted, bench-local]` rather than becoming a list), so the
                # comparison is the only thing the gate asks of it: the routing verdict.
                self.assertEqual(
                    "self-hosted" in str(job.get("runs-on", "")),
                    gate._is_self_hosted(got["runs-on"]),
                    f"{path.name}:{name} runs-on",
                )
                reference = job.get("steps") or []
                self.assertEqual(len(reference), len(got["steps"]), f"{path.name}:{name} step count")
                for ref, mine_step in zip(reference, got["steps"]):
                    for key in ("name", "if", "run", "uses"):
                        value = ref.get(key)
                        if isinstance(value, str) and "\n" not in value:
                            self.assertEqual(value.strip(), (mine_step.get(key) or "").strip(), f"{name}.{key}")
                    # `with:` is the one nested mapping the reader keeps — and only when
                    # every value in it is a plain one-line scalar; a `path: |` block
                    # records the documented `None` sentinel instead, so those are not
                    # compared. PyYAML types `false` as a bool and the reader as text,
                    # so the comparison is over spellings.
                    plain = isinstance(ref.get("with"), dict) and all(
                        "\n" not in str(v) for v in ref["with"].values()
                    )
                    if plain:
                        expected = {k: str(v).lower() for k, v in ref["with"].items()}
                        actual = {k: str(v).lower() for k, v in (mine_step.get("with") or {}).items()}
                        self.assertEqual(expected, actual, f"{name}.with")
                checked_jobs += 1
        self.assertGreater(checked_jobs, 40, "the sweep should cover the whole workflow tree")


if __name__ == "__main__":
    unittest.main()
