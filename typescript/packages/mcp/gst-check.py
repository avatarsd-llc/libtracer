#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Parse a gst-launch-1.0 pipeline with GStreamer's own parser and print its elements as JSON.

libtracer-mcp runs this before it launches a pipeline:
    gst-check.py --allow <factory,factory,...> -- <the gst-launch-1.0 arguments minus -e/-q>
gst-launch-1.0 parses the same arguments with the same gst_parse_launchv. Every element factory
not on --allow is dropped from the registry FIRST, after every allowed factory's plugin is
loaded (a plugin load would register dropped siblings again), so the parser builds only allowed
factories. An element-valued property is never walked here: the server refuses it when set.
The pipeline is never set to a running state, so no element opens a file, a socket or a device
here. The policy checks run in the server, on this output.

Output: {"elements": [{"factory", "source", "sink", "props": {name: {"v", "d", "k", "s"?, "wo"?}}}]}
on success, one entry per writable property: its value, whether it equals the value a fresh
instance of the same factory holds ("d"), its kind (scalar, enum, string, strv, object, boxed or
other), and "wo" when it is write-only; plus "tmpdir", GLib's temporary folder here.
{"refused": "<factory>"} when the pipeline names a factory not allowed; {"error": "..."} when it
does not parse; {"unsupported": "..."} below the GLib floor, 2.64. Each exits with status 2.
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


SCALARS = {
    GObject.TYPE_BOOLEAN, GObject.TYPE_INT, GObject.TYPE_UINT, GObject.TYPE_INT64, GObject.TYPE_UINT64,
    GObject.TYPE_LONG, GObject.TYPE_ULONG, GObject.TYPE_FLOAT, GObject.TYPE_DOUBLE, GObject.TYPE_CHAR, GObject.TYPE_UCHAR,
}


def kind_of(t):
    """A property type as the server classes it: scalar, enum, string, strv, object, boxed or other."""
    fund = GObject.type_fundamental(t)
    if t == GObject.TYPE_STRING:
        return "string"
    if t in SCALARS:
        return "scalar"
    if fund in (GObject.TYPE_ENUM, GObject.TYPE_FLAGS):
        return "enum"
    if t == GObject.TYPE_STRV:
        return "strv"
    if fund == GObject.TYPE_OBJECT:
        return "object"
    if fund == GObject.TYPE_BOXED:
        return "boxed"
    return "other"


FRESH = {}


def fresh_value(factory, name, spec):
    """The value a fresh, untouched instance of @factory holds for property @name, as plain()."""
    key = factory.get_name()
    if key not in FRESH:
        FRESH[key] = factory.create(None)
    el = FRESH[key]
    if el is None:
        return plain(spec.default_value)
    return plain(el.get_property(name))


def describe(el):
    """The factory, whether it is a source or a sink by its pad templates, and its writable properties."""
    factory = el.get_factory()
    templates = factory.get_static_pad_templates() if factory else []
    has_sink = any(t.direction == Gst.PadDirection.SINK for t in templates)
    has_src = any(t.direction == Gst.PadDirection.SRC for t in templates)
    props = {}
    for spec in el.list_properties():
        if not spec.flags & GObject.ParamFlags.WRITABLE or spec.name in ("name", "parent"):
            continue
        kind = kind_of(spec.value_type)
        if not spec.flags & GObject.ParamFlags.READABLE:
            # Write-only: its value cannot be read back; the server judges it by the arguments.
            props[spec.name] = {"v": None, "d": True, "k": kind, "wo": True}
            continue
        try:
            v = el.get_property(spec.name)
        except Exception:  # noqa: BLE001 - unreadable: reported, so it is refused unless safe
            props[spec.name] = {"v": None, "d": False, "k": kind, "ur": True}
            continue
        # Judged against a fresh instance of the same factory, whatever the pipeline spelt: a
        # value the pipeline changed differs from it, however the name was written.
        try:
            d = factory is not None and plain(v) == fresh_value(factory, spec.name, spec)
        except Exception:  # noqa: BLE001 - nothing to compare with: treated as set
            d = False
        props[spec.name] = {"v": plain(v), "d": bool(d), "k": kind, "s": kind == "string"}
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
    # The floor: before GLib 2.64 a property name is canonicalised differently (`%` reads as `-`),
    # which the server's text rule is not written for.
    if GLib.check_version(2, 64, 0) is not None:
        print(json.dumps({"unsupported": f"GLib 2.64 or newer is needed; this is {GLib.MAJOR_VERSION}.{GLib.MINOR_VERSION}.{GLib.MICRO_VERSION}"}))
        return 2
    Gst.init(None)
    registry = Gst.Registry.get()
    # Load every allowed factory's plugin first: loading a plugin registers all its features
    # again, so a sibling dropped before the load would come back.
    for feature in registry.get_feature_list(Gst.ElementFactory):
        if feature.get_name() in allow:
            feature.load()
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
    print(json.dumps({"elements": [describe(e) for e in elements], "tmpdir": GLib.get_tmp_dir()}))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
