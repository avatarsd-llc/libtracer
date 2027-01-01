#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Parse a gst-launch-1.0 pipeline with GStreamer's own parser and print its elements as JSON.

libtracer-mcp runs this before it launches a pipeline:
    gst-check.py --allow <factory,factory,...> -- <the gst-launch-1.0 arguments minus -e/-q>
gst-launch-1.0 parses the same arguments with the same gst_parse_launchv. Every element factory
not on --allow is dropped from the registry FIRST, so the parser builds and configures only
allowed elements; the pipeline is never set to a running state, so no element opens a file, a
socket or a device here. The policy checks run in the server, on this output.

Output: {"elements": [{"factory", "source", "sink", "props": {name: {"v", "d", "s"}}}]} on
success; {"refused": "<factory>"} when the pipeline names a factory not allowed; {"error": "..."}
when it does not parse. Both refusals exit with status 2.
"""

import json
import re
import sys

import gi

gi.require_version("Gst", "1.0")
from gi.repository import GLib, GObject, Gst  # noqa: E402


def plain(v):
    """A JSON value for a property value: scalars as they are, anything else as its text."""
    if v is None or isinstance(v, (bool, str)):
        return v
    if isinstance(v, (int, float)) and type(v) in (int, float):
        return v
    try:
        return v.to_string()
    except AttributeError:
        return str(v)


def describe(el):
    """The factory, whether it is a source or a sink by its pad templates, and its readable properties."""
    factory = el.get_factory()
    templates = factory.get_static_pad_templates() if factory else []
    has_sink = any(t.direction == Gst.PadDirection.SINK for t in templates)
    has_src = any(t.direction == Gst.PadDirection.SRC for t in templates)
    props = {}
    for spec in el.list_properties():
        if not spec.flags & GObject.ParamFlags.READABLE or spec.name in ("name", "parent"):
            continue
        try:
            v = el.get_property(spec.name)
        except Exception:  # noqa: BLE001 - a property that cannot be read is not reported
            continue
        try:
            d = bool(v == spec.default_value)
        except Exception:  # noqa: BLE001 - no comparable default: treated as set
            d = False
        props[spec.name] = {"v": plain(v), "d": d, "s": spec.value_type == GObject.TYPE_STRING}
    return {
        "factory": factory.get_name() if factory else type(el).__name__.lower(),
        "source": not has_sink and has_src,
        "sink": not has_src and has_sink,
        "props": props,
    }


def main(argv):
    if len(argv) < 3 or argv[0] != "--allow" or argv[2] != "--":
        print(json.dumps({"error": "usage: gst-check.py --allow <factories> -- <pipeline>"}))
        return 2
    allow = set(argv[1].split(","))
    pipeline = argv[3:]
    Gst.init(None)
    registry = Gst.Registry.get()
    dropped = set()
    for feature in registry.get_feature_list(Gst.ElementFactory):
        if feature.get_name() not in allow:
            dropped.add(feature.get_name())
            registry.remove_feature(feature)
    try:
        top = Gst.parse_launchv_full(pipeline, None, Gst.ParseFlags.FATAL_ERRORS)
    except GLib.Error as e:
        missing = re.search(r'no element "([^"]+)"', e.message)
        if missing and missing.group(1) in dropped:
            print(json.dumps({"refused": missing.group(1)}))
        else:
            print(json.dumps({"error": e.message}))
        return 2
    elements = [top]
    if isinstance(top, Gst.Bin):
        it = top.iterate_recurse()
        while True:
            res, el = it.next()
            if res == Gst.IteratorResult.DONE:
                break
            if res != Gst.IteratorResult.OK:
                print(json.dumps({"error": "the pipeline changed while it was walked"}))
                return 2
            elements.append(el)
    print(json.dumps({"elements": [describe(e) for e in elements]}))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
