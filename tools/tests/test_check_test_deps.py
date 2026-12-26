# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""tools/check_test_deps.py: a third-party import is declared or optional, never silent."""

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import check_test_deps as ctd  # noqa: E402


def check(src: str, decl=None, local=()):
    with tempfile.TemporaryDirectory() as d:
        f = Path(d) / "t.py"
        f.write_text(src)
        return ctd.problems([f], set(local), decl or {})


class Deps(unittest.TestCase):
    def test_an_undeclared_import_fails_by_name(self):
        bad = check("import yaml\n")
        self.assertEqual(len(bad), 1)
        self.assertIn("`yaml`", bad[0])

    def test_a_guarded_import_is_optional(self):
        self.assertEqual(check("try:\n    import yaml\nexcept ImportError:\n    yaml = None\n"), [])
        self.assertEqual(check("def f():\n    try:\n        import yaml\n    except (ModuleNotFoundError, OSError):\n        pass\n"), [])

    def test_a_handler_that_does_not_catch_the_import_error_is_no_guard(self):
        self.assertEqual(len(check("try:\n    import yaml\nexcept KeyError:\n    pass\n")), 1)

    def test_declared_stdlib_and_local_pass(self):
        self.assertEqual(check("import lizard\nimport json\nimport mine\n", {"lizard": "lizard==1"}, ["mine"]), [])

    def test_a_probed_module_is_optional_in_the_whole_file(self):
        src = "try:\n    import lupa\nexcept Exception:\n    pass\ndef g():\n    from lupa import LuaRuntime\n"
        self.assertEqual(check(src), [])

    def test_module_notes_are_read(self):
        got = ctd.declared("lizard==1.24.0   # module: lizard, lizard_ext\n# comment\n")
        self.assertEqual(got, {"lizard": "lizard==1.24.0", "lizard_ext": "lizard==1.24.0"})

    def test_the_tree_passes(self):
        self.assertEqual(ctd.main(), 0)


if __name__ == "__main__":
    unittest.main()
