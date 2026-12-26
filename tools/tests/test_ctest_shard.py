# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""tools/ctest_shard.py: shards partition the suite and carry the targets they run."""

import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import ctest_shard  # noqa: E402

B = "/b"
BY_PATH = {n: {n} for n in ("a_test", "b_test", "c_test", "fix_test", "big_test")}
COST = {"a_test": 1, "b_test": 1, "c_test": 1, "fix_test": 1, "big_test": 9, "lib": 30}


def t(name, cmd, **props):
    return {"name": name, "command": cmd,
            "properties": [{"name": k, "value": v} for k, v in props.items()]}


TESTS = [
    t("a", [f"{B}/tests/a_test"]),
    t("a2", [f"{B}/tests/a_test", "--case", "2"]),
    t("b", [f"{B}/tests/b_test"], FIXTURES_REQUIRED=["srv"]),
    t("srv_up", [f"{B}/tests/fix_test"], FIXTURES_SETUP=["srv"]),
    t("c", ["/usr/bin/python3", "x.py"], ENVIRONMENT=[f"BIN={B}/tests/c_test"]),
    t("big", [f"{B}/tests/big_test"]),
    t("tripwire", ["/usr/bin/cmake", "--build", B, "--target", "nope"]),
]


class Shard(unittest.TestCase):
    def shards(self, n):
        return [ctest_shard.plan(TESTS, BY_PATH, COST, i, n) for i in range(1, n + 1)]

    def test_partition(self):
        for n in (1, 2, 3):
            got = [name for tests, _, _ in self.shards(n) for name in tests]
            self.assertEqual(sorted(got), sorted(x["name"] for x in TESTS), n)

    def test_targets_follow_tests(self):
        for tests, targets, _ in self.shards(3):
            if "c" in tests:
                self.assertIn("c_test", targets)  # named through ENVIRONMENT
            if "a" in tests:
                self.assertIn("a2", tests)  # same target, same shard

    def test_fixture_travels_with_its_user(self):
        for tests, targets, _ in self.shards(3):
            self.assertEqual("b" in tests, "srv_up" in tests)
            if "b" in tests:
                self.assertTrue({"b_test", "fix_test"} <= set(targets))

    def test_orphans_go_to_the_catch_all(self):
        # The cmake tripwire names no built executable: it lands in the last shard, which
        # still builds only named targets because the tripwire builds its own.
        for n in (1, 2, 3):
            shards = self.shards(n)
            self.assertIn("tripwire", shards[-1][0])
            self.assertTrue(n == 1 or shards[-1][1], "a self-building orphan must not force a full build")

    def test_a_compiler_check_needs_nothing_prebuilt(self):
        tests = TESTS + [t("hdr", ["/usr/bin/c++", "-std=c++23", "-fsyntax-only", "x.cpp"])]
        mine, targets, _ = ctest_shard.plan(tests, BY_PATH, COST, 2, 2)
        self.assertIn("hdr", mine)
        self.assertNotEqual(targets, [], "a header check must not force a full build")

    def test_unexplained_orphan_builds_everything(self):
        tests = TESTS + [t("mystery", ["/bin/sh", "run.sh"])]
        for n in (1, 2, 3):
            mine, targets, _ = ctest_shard.plan(tests, BY_PATH, COST, n, n)
            self.assertIn("mystery", mine)
            self.assertEqual(targets, [], "the catch-all builds every target")
            got = [x for i in range(1, n + 1) for x in ctest_shard.plan(tests, BY_PATH, COST, i, n)[0]]
            self.assertEqual(sorted(got), sorted(x["name"] for x in tests))

    def test_check_refuses_a_lost_or_doubled_test(self):
        names = ["a", "b", "c"]
        ctest_shard.check(names, [(["a"], []), (["b", "c"], [])])
        with self.assertRaises(SystemExit):
            ctest_shard.check(names, [(["a"], []), (["b"], [])])
        with self.assertRaises(SystemExit):
            ctest_shard.check(names, [(["a", "b"], []), (["b", "c"], [])])

    def test_testfile_commands_are_read_before_the_build(self):
        import tempfile
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "tests").mkdir()
            (root / "CTestTestfile.cmake").write_text('subdirs("tests")\n')
            (root / "tests" / "CTestTestfile.cmake").write_text(
                'add_test([=[byteorder]=] "/b/tests/byteorder_test")\n'
                'set_tests_properties([=[byteorder]=] PROPERTIES  TIMEOUT "120")\n'
                'add_test([=[trip]=] "/usr/bin/cmake" "--build" "/b" "--target" "x y")\n'
                'add_test(old_style "/b/tests/old_test" "arg")\n')
            got = ctest_shard.testfile_commands(root)
        self.assertEqual(got["byteorder"], ["/b/tests/byteorder_test"])
        self.assertEqual(got["trip"], ["/usr/bin/cmake", "--build", "/b", "--target", "x y"])
        self.assertEqual(got["old_style"], ["/b/tests/old_test", "arg"])

    def test_regex_matches_exactly(self):
        rx = re.compile(ctest_shard.regex(["a", "x.y", "c+"]))
        self.assertTrue(rx.match("x.y") and rx.match("c+") and rx.match("a"))
        self.assertFalse(rx.match("xzy") or rx.match("ab"))


if __name__ == "__main__":
    unittest.main()
