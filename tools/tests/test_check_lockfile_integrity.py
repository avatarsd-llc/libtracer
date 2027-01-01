# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Tests for tools/check_lockfile_integrity.py: a tampered entry fails, with no network."""
import importlib.util
import pathlib
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
_spec = importlib.util.spec_from_file_location("cli", ROOT / "tools" / "check_lockfile_integrity.py")
cli = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(cli)

TARBALL = b"the real ws tarball"
EVIL = b"something else"
URL = "https://registry.npmjs.org/ws/-/ws-8.21.0.tgz"
SCOPED_URL = "https://registry.npmjs.org/@types/ws/-/ws-8.18.1.tgz"


def registry(url):
    """A fake registry: the two canonical URLs serve their real bytes; anything else is refused."""
    if url in (URL, SCOPED_URL):
        return TARBALL
    raise OSError("404")


def lock(**entries):
    """A lockfile with a workspace link plus @p entries."""
    packages = {
        "": {"name": "root", "workspaces": ["packages/*"]},
        "packages/y": {"name": "@x/y", "version": "1.0.0"},
        "node_modules/@x/y": {"resolved": "packages/y", "link": True},
    }
    packages.update(entries)
    return {"packages": packages}


GOOD = {"version": "8.21.0", "resolved": URL, "integrity": cli.sha512_sri(TARBALL)}


class CheckTest(unittest.TestCase):
    def test_a_true_lockfile_passes_and_links_are_skipped(self):
        scoped = {"version": "8.18.1", "resolved": SCOPED_URL, "integrity": cli.sha512_sri(TARBALL)}
        self.assertEqual(cli.check(lock(**{"node_modules/ws": GOOD, "node_modules/@types/ws": scoped}), registry), [])

    def test_a_rewritten_integrity_fails(self):
        bad = dict(GOOD, integrity=cli.sha512_sri(EVIL))
        problems = cli.check(lock(**{"node_modules/ws": bad}), registry)
        self.assertEqual(len(problems), 1)
        self.assertIn("hashes to", problems[0])

    def test_resolved_and_integrity_rewritten_together_fail(self):
        """The attack regeneration cannot see: both fields point at another tarball."""
        bad = dict(GOOD, resolved="https://evil.example/ws-8.21.0.tgz", integrity=cli.sha512_sri(EVIL))
        problems = cli.check(lock(**{"node_modules/ws": bad}), registry)
        self.assertIn("is not the registry tarball", problems[0])

    def test_another_packages_tarball_on_the_registry_fails(self):
        other = "https://registry.npmjs.org/evil/-/evil-1.0.0.tgz"
        problems = cli.check(lock(**{"node_modules/ws": dict(GOOD, resolved=other)}), registry)
        self.assertIn("is not the registry tarball", problems[0])

    def test_a_weak_or_missing_digest_fails(self):
        for integrity in ("sha1-abc", ""):
            problems = cli.check(lock(**{"node_modules/ws": dict(GOOD, integrity=integrity)}), registry)
            self.assertIn("not a sha512 digest", problems[0], integrity)

    def test_a_failed_fetch_fails(self):
        def down(_url):
            raise OSError("timed out")

        self.assertIn("fetching", cli.check(lock(**{"node_modules/ws": GOOD}), down)[0])

    def test_an_aliased_entry_is_refused(self):
        """An own `name` would let node_modules/ws install another package's true tarball."""
        problems = cli.check(lock(**{"node_modules/ws": dict(GOOD, name="evil")}), registry)
        self.assertIn("aliased install", problems[0])

    def test_an_entry_without_resolved_is_refused(self):
        """An alias with no `resolved` used to be skipped before the alias check ran."""
        entry = {"name": "inherits", "version": "2.0.4", "integrity": cli.sha512_sri(TARBALL)}
        problems = cli.check(lock(**{"node_modules/isarray": entry}), registry)
        self.assertEqual(len(problems), 1)
        self.assertIn("no resolved tarball", problems[0])

    def test_a_link_outside_the_workspaces_is_refused(self):
        for target in ("tools/evil", "packages/missing", "node_modules/ws", None):
            entry = {"resolved": target, "link": True} if target else {"link": True}
            problems = cli.check(lock(**{"node_modules/ws": GOOD, "node_modules/isarray": entry}), registry)
            self.assertEqual(len(problems), 1, target)
            self.assertIn("not a workspace directory", problems[0], target)

    def test_a_link_under_another_name_is_refused(self):
        """node_modules/ws may not link the workspace published as @x/y."""
        problems = cli.check(lock(**{"node_modules/ws": {"resolved": "packages/y", "link": True}}), registry)
        self.assertEqual(len(problems), 1)
        self.assertIn("whose name is '@x/y', not 'ws'", problems[0])

    def test_a_link_to_a_key_outside_the_workspace_globs_is_refused(self):
        """A node_modules/-free key that the root's workspaces do not name is no workspace."""
        extra = {"tools/evil": {"name": "ws", "version": "1.0.0"}, "packages/a/b": {"name": "ws", "version": "1.0.0"}}
        for target in extra:
            data = lock(**{"node_modules/ws": {"resolved": target, "link": True}})
            data["packages"].update(extra)
            problems = cli.check(data, registry)
            self.assertEqual(len(problems), 1, target)
            self.assertIn("not a workspace directory", problems[0], target)

    def test_workspace_globs_match_one_segment_per_star(self):
        self.assertTrue(cli.matches_workspaces("packages/core", ["packages/*"]))
        self.assertFalse(cli.matches_workspaces("packages/a/b", ["packages/*"]))
        self.assertFalse(cli.matches_workspaces("tools/x", ["packages/*"]))

    def test_nested_names(self):
        self.assertEqual(cli.package_name("node_modules/a/node_modules/@s/b"), "@s/b")
        self.assertEqual(cli.expected_url("@s/b", "1.2.3"), "https://registry.npmjs.org/@s/b/-/b-1.2.3.tgz")


if __name__ == "__main__":
    unittest.main()
