#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""For each factory named on the command line, the names of its writable string properties.

Output: {"props": {factory: [name, ...]}, "missing": [factory, ...]}, for gst.test.mjs's audit.
"""

import json
import sys

import gi

gi.require_version("Gst", "1.0")
from gi.repository import GObject, Gst  # noqa: E402

Gst.init(None)
props, missing = {}, []
for name in sys.argv[1:]:
    el = Gst.ElementFactory.make(name, None)
    if el is None:
        missing.append(name)
        continue
    props[name] = [
        p.name
        for p in el.list_properties()
        if p.value_type == GObject.TYPE_STRING
        and p.flags & GObject.ParamFlags.WRITABLE
        and p.name not in ("name", "parent")
    ]
print(json.dumps({"props": props, "missing": missing}))
