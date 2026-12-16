# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""The MCU lane's footprint table, read from the latest release's consumption manifest (#2380).

The figures on the MCU page are never typed. Each release carries a consumption manifest
(tools/consumption_manifest.py, #2892), and the docs workflow fetches the latest release's
copy into ``docs/_extra/consumption-manifest.json``. ``{footprint-table}`` renders one row
per measured node from it:

- the required-modules node on Cortex-M0 (the manifest's ``node`` section, from
  tools/cortexm0_footprint.py), the gated footprint;
- the same node on the ESP32-C6's RV32 core (``node``, from tools/rv32_footprint.py);
- the libtracer component inside the ESP-IDF full_node app (``flash`` and ``static_ram``,
  from tools/esp_size_gate.py).

A row the manifest does not carry, because no release has one yet or the release predates
the row, says it starts with the next release. A missing or unreadable manifest does the
same for every row; it never fails the docs build.
"""
import json
import os
import pathlib

HEADER = ["Target", "Scale", "What is measured", "Flash", "Static RAM", "Toolchain", "Release"]

#: (target, scale, what is measured, (section, flash id), (section, static RAM id))
SOURCES = [
    ("Cortex-M0", "NARROW", "the required-modules node, gated",
     ("node", "Cortex-M0 node: flash"), ("node", "Cortex-M0 node: static RAM")),
    ("RV32 (ESP32-C6 core)", "NARROW", "the same node, report-only",
     ("node", "RV32 node: flash"), ("node", "RV32 node: static RAM")),
    ("ESP32-C6, ESP-IDF", "MID", "libtracer.a in the full_node app, report-only",
     ("flash", "full_node: libtracer component"),
     ("static_ram", "full_node: libtracer component")),
]

NEXT_RELEASE = "starts with the next release"


def _figure(manifest, section, fig_id):
    """@brief The figure @p fig_id of @p section, or None when the manifest has none."""
    for fig in manifest.get(section) or []:
        if isinstance(fig, dict) and fig.get("id") == fig_id:
            value = fig.get("value")
            if isinstance(value, int) and not isinstance(value, bool):
                return fig
    return None


def load(path):
    """@brief The manifest at @p path, or None when it is missing or unreadable."""
    try:
        data = json.loads(pathlib.Path(path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None
    return data if isinstance(data, dict) else None


def rows(manifest):
    """@brief One row per source, in SOURCES order, from @p manifest (None: no manifest)."""
    out = []
    release = (manifest or {}).get("release") or "none"
    for target, scale, what, flash_ref, ram_ref in SOURCES:
        flash = _figure(manifest, *flash_ref) if manifest else None
        if flash is None:
            out.append([target, scale, what, NEXT_RELEASE, NEXT_RELEASE, NEXT_RELEASE, "none"])
            continue
        ram = _figure(manifest, *ram_ref)
        toolchain = (flash.get("config") or {}).get("toolchain") or "not recorded"
        out.append([target, scale, what, f"{flash['value']:,} B",
                    f"{ram['value']:,} B" if ram else "n/a", toolchain, release])
    return out


def setup(app):
    from docutils import nodes as dn
    from docutils.parsers.rst import Directive

    class FootprintTable(Directive):
        has_content = False

        def run(self):
            env = self.state.document.settings.env
            default = pathlib.Path(env.srcdir) / "docs" / "_extra" / "consumption-manifest.json"
            path = pathlib.Path(os.environ.get("LIBTRACER_CONSUMPTION_MANIFEST") or default)
            env.note_dependency(str(path))
            table = dn.table(classes=["lt-footprint"])
            group = dn.tgroup(cols=len(HEADER))
            table += group
            for _ in HEADER:
                group += dn.colspec(colwidth=1)
            head = dn.thead()
            group += head
            body_node = dn.tbody()
            group += body_node
            for parent, cells in [(head, HEADER)] + [(body_node, r) for r in rows(load(path))]:
                row = dn.row()
                for text in cells:
                    entry = dn.entry()
                    entry += dn.paragraph(text=text)
                    row += entry
                parent += row
            return [table]

    app.add_directive("footprint-table", FootprintTable)
    return {"parallel_read_safe": True, "parallel_write_safe": True}
