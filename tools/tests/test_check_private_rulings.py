#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Unit tests for `tools/check_private_rulings.py` (#3198).

Run with ``python3 -m unittest discover -s tools/tests -p "test_check_private_rulings.py"``.
"""
import os
import sys
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))

import check_private_rulings as cpr  # noqa: E402


def flagged(text, rel="cpp/core/include/libtracer/x.hpp"):
    """The line numbers @p text is flagged on, as if it were the file @p rel."""
    return [no for no, _ in cpr.hits_in(rel, text)]


class PrivateRulingTest(unittest.TestCase):
    """What the gate refuses, and the public anchors it accepts."""

    def test_a_bare_number_is_flagged(self):
        """Every spelling of a ruling cited by a bare number."""
        for text in ("waived under ruling 131.", "(Ruling 124)", "rulings 83/85/93, #2774",
                     "(#2892, ruling 161)", "maintainer ruling 69"):
            with self.subTest(text):
                self.assertEqual(flagged(text), [1])

    def test_a_dated_ruling_passes(self):
        """A maintainer ruling is cited by its date, which a reader can place."""
        self.assertEqual(flagged("(maintainer ruling 2026-10-07): a run"), [])
        self.assertEqual(flagged("(owner rulings 2026-10-29)"), [])

    def test_a_public_anchor_directly_before_passes(self):
        """An issue's, RFC's, ADR's or section's own numbered ruling."""
        for text in ("(#2374 ruling 1)", "RFC-0028 §11 ruling 3", "ADR-0071 ruling 2",
                     "§11 ruling 4 as amended",
                     "[#867](https://github.com/avatarsd-llc/libtracer/issues/867) ruling 2"):
            with self.subTest(text):
                self.assertEqual(flagged(text), [])

    def test_an_anchor_wrapped_onto_the_previous_line_passes(self):
        """A comment that breaks between the anchor and the ruling still anchors it."""
        self.assertEqual(flagged(" * at link-up (#1294\n *        ruling 3) — one peer"), [])
        self.assertEqual(flagged("# per #2374\n# ruling 5 the banner"), [])

    def test_an_anchor_further_back_does_not_count(self):
        """A comma or other words between anchor and ruling leave the number unexplained."""
        self.assertEqual(flagged("(#2827, ruling 102)"), [1])
        self.assertEqual(flagged("#2672 under ruling 49"), [1])

    def test_an_rfc_cites_its_own_rulings_bare(self):
        """Under docs/spec/rfcs/ a bare number is the RFC's own ruling, but never after
        "maintainer"."""
        rfc = "docs/spec/rfcs/0029-one-path-primitive.md"
        self.assertEqual(flagged("Rejected by ruling 1.", rfc), [])
        self.assertEqual(flagged("accepted (maintainer ruling 84)", rfc), [1])
        self.assertEqual(flagged("Maintainer ruling 62 of 2026-11-09 placed it", rfc), [1])

    def test_the_line_number_is_reported_once(self):
        """Two hits on one line report that line once; a later line reports its own."""
        self.assertEqual(flagged("ruling 1 and ruling 2\nok\nRuling 3"), [1, 3])

    def test_the_tree_passes(self):
        """The gate holds on the tree as committed."""
        self.assertEqual(cpr.main(), 0)


if __name__ == "__main__":
    unittest.main()
