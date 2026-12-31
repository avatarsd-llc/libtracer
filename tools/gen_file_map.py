#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
"""Generate docs/modules/file-map.md: every public header, its module page, its purpose.

The purpose column is each header's own file-level ``@file`` / ``@brief`` block. The
module page comes from PAGES below, the one hand-kept assignment. ``--check`` fails
(exit 1) when the committed page is stale, when a public header has no row in PAGES,
when PAGES names a header or page that does not exist, or when a header has no
``@file`` / ``@brief`` block. Stdlib only; same shape as tools/gen_record_index.py.
"""

import argparse
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "docs" / "modules" / "file-map.md"
HEADER_GLOBS = ("cpp/core/include/libtracer/core/*.hpp", "cpp/links/*/include/libtracer/*/*.hpp",
                "cpp/core/include/libtracer/*.hpp",
                "cpp/platform/*/include/libtracer/platform/*.hpp",
                "cpp/platform/linux/*/include/libtracer/*/*.hpp",
                "cpp/platform/blocks/*/include/libtracer/platform/*.hpp",
                "cpp/platform/esp-idf/*/include/libtracer/*/*.hpp",
                "cpp/platform/stm32-freertos/*/include/libtracer/*/*.hpp")
# A platform header is named in PAGES by its folder under cpp/platform (#3253): every platform
# answers the same seam header names, so a file name alone names several headers there. A
# platform's own module is named the same way (`linux/quic/transport_quic.hpp`, #3257).
PLATFORM = "cpp/platform/"
BLOB = "https://github.com/avatarsd-llc/libtracer/blob/main/"

# Module page (under docs/modules/) -> the public headers it owns. Every public header
# appears exactly once; a new header fails --check until it is placed here.
PAGES = {
    "index.md": ["tracer.hpp"],
    "config.md": [
        "config.hpp", "reclaim.hpp", "guard.hpp", "guard_mutex.hpp",
        "init_fault.hpp", "sync.hpp",
    ],
    "status.md": ["status.hpp", "error.hpp"],
    "instrumentation.md": ["pin_instrument.hpp"],
    "segment.md": ["segment.hpp"],
    "backends.md": [
        "backend.hpp", "placement.hpp", "mem_heap.hpp", "mem_borrowed.hpp", "mem_pool.hpp",
        "mem_source.hpp", "mem_string.hpp", "mem_sorted_map.hpp", "mem_chunked_map.hpp",
        "mem_poly_ptr.hpp",
        "mem_source_backend.hpp", "mem_source_pmr.hpp", "mem_source_sync.hpp", "linux/cuda/mem_cuda.hpp",
        "mem_slab_pool.hpp",
        "mem_arena.hpp",
    ],
    "views.md": ["view.hpp", "rope.hpp"],
    "frame-codec.md": [
        "tlv.hpp", "frame.hpp", "tlv_emit.hpp", "tlv_arena.hpp", "tlv_view.hpp", "grammar.hpp",
        "rope_decode.hpp", "byteorder.hpp", "crc.hpp", "batch.hpp",
        "packed_path.hpp", "path_element.hpp", "path_ref.hpp", "path_pair.hpp", "pair.hpp",
        "key_view.hpp",
        "length_prefix_framer.hpp", "ws_seal.hpp",
    ],
    "path.md": ["path.hpp"],
    "graph.md": [
        "graph.hpp", "vertex.hpp", "vertex_handle.hpp", "value.hpp", "hook.hpp", "app_fields.hpp",
        "function_ref.hpp", "subscriber.hpp", "subscription_selector.hpp",
        "vertex_stripe.hpp", "lkv_slot.hpp", "edge_pin.hpp", "qsbr.hpp", "link_id.hpp",
        "link_index.hpp", "seq_latch.hpp", "path_object.hpp",
    ],
    "security-acl.md": ["security_acl.hpp", "acl_ace.hpp"],
    "security-noise.md": [
        "security_noise.hpp", "security_noise_crypto.hpp", "transport_noise.hpp",
        "transport_noise_ws.hpp",
        "identity_key.hpp", "verifier.hpp", "ed25519.hpp",
        "blocks/openssl/crypto.hpp", "blocks/sodium/crypto.hpp", "blocks/psa-crypto/crypto.hpp",
    ],
    "fwd-router.md": [
        "fwd_router.hpp", "fwd_frame_view.hpp", "op_resolve.hpp",
        "child_registry.hpp", "transport_vertex.hpp",
        "sink_slot.hpp",
    ],
    "transport.md": [
        "transport.hpp", "peer_handle.hpp", "peer_names.hpp", "link_kind.hpp", "loopback.hpp",
        "transport_udp.hpp", "transport_tcp.hpp", "transport_ws.hpp", "http_responder.hpp", "ws.hpp", "ws_http.hpp", "ws_assembler.hpp", "ws_framing.hpp",
        "frame_ingress.hpp", "linux/quic/transport_quic.hpp",
        "linux/webtransport/transport_webtransport.hpp", "blocks/posix-sockets/posix_endpoint.hpp", "iov_table.hpp",
        "egress.hpp",
        "park.hpp",
        "receiver_slot.hpp", "self_heal_link.hpp", "builtin_transports.hpp",
        "transport_factory.hpp",
    ],
    "platform.md": [
        "blocks/std/sync.hpp", "blocks/inline/inline_sync.hpp",
        "linux/thread_id.hpp", "linux/random.hpp", "blocks/freertos/thread_id.hpp",
        "blocks/freertos/sync.hpp", "blocks/freertos/critical_guard.hpp",
        "blocks/freertos/critical_pool.hpp", "esp-idf/random.hpp",
        "esp-idf/twai/twai_link.hpp",
        "stm32-freertos/random.hpp", "stm32-freertos/stm32_config.hpp",
        "stm32-freertos/can/stm32_can_link.hpp",
        "baremetal/sync.hpp", "baremetal/thread_id.hpp", "baremetal/random.hpp",
        "baremetal/baremetal_config.hpp",
        "blocks/posix-sockets/socket.hpp", "blocks/posix-sockets/wait.hpp",
    ],
    "connection-config.md": ["conn_spec.hpp", "config_reader.hpp", "linux/quic/tls_profile.hpp"],
    "can.md": [
        "can.hpp", "can_framing.hpp", "can_reassembly.hpp", "can_tx_pool.hpp",
        "transport_can.hpp", "inline_fn.hpp",
    ],
}

# The first `@file` block, its `@brief` running to a blank comment line, a new command or
# the block's end.
BRIEF_RE = re.compile(r"^ \* @file\n \* @brief (.*?)\n \*(?:\n| @|/)", re.M | re.S)


def brief_of(path):
    """Return the one-line @brief of a header's leading file block, or raise ValueError."""
    m = BRIEF_RE.search(path.read_text(encoding="utf-8"))
    if not m:
        raise ValueError(f"{path.relative_to(ROOT)}: no /** @file @brief */ block")
    text = " ".join(line.lstrip(" *") for line in m.group(1).splitlines())
    # `%word` is Doxygen's autolink escape; it is not part of the text.
    return re.sub(r"%(?=\w)", "", text).replace("|", "\\|")


def key_of(path):
    """The name PAGES gives a header: its file name, or for a platform header its folder under
    cpp/platform and its file name (`blocks/std/sync.hpp`)."""
    rel = path.relative_to(ROOT).as_posix()
    if rel.startswith(PLATFORM):
        return rel[len(PLATFORM):].split("/include/")[0] + "/" + path.name
    return path.name


def render():
    """Return the full page as a string, or raise ValueError listing every problem."""
    headers = sorted(p for g in HEADER_GLOBS for p in ROOT.glob(g))
    page_of, errors = {}, []
    for page, names in PAGES.items():
        if not (OUT.parent / page).exists():
            errors.append(f"PAGES names a missing page docs/modules/{page}")
        for name in names:
            if name in page_of:
                errors.append(f"{name}: assigned to both {page_of[name]} and {page}")
            page_of[name] = page
    by_name = {}
    for h in headers:
        if key_of(h) in by_name:
            errors.append(f"{key_of(h)}: two public headers share this name")
        by_name[key_of(h)] = h
    errors += [f"{n}: public header with no row in PAGES" for n in sorted(set(by_name) - set(page_of))]
    errors += [f"{n}: in PAGES but no such public header" for n in sorted(set(page_of) - set(by_name))]
    rows = []
    for h in headers:
        try:
            brief = brief_of(h)
        except ValueError as e:
            errors.append(str(e))
            continue
        rel = h.relative_to(ROOT).as_posix()
        page = page_of.get(key_of(h))
        if page:
            rows.append(f"| [`{rel}`]({BLOB}{rel}) | [{page[:-3]}]({page}) | {brief} |")
    if errors:
        raise ValueError("\n".join(errors))
    return "\n".join([
        "<!-- GENERATED by tools/gen_file_map.py from each header's @file @brief. "
        "Do not edit; run the script. -->",
        "",
        "# File map",
        "",
        "Every public header of the reference C++ implementation, the module page that "
        "documents it, and the header's own one-line purpose (its `@file` `@brief`). The page "
        "is generated by `tools/gen_file_map.py`, and CI fails when a public header has no row "
        "or the page drifts. To place a new header, add it to `PAGES` in that script and run it.",
        "",
        "| Header | Module page | Purpose |",
        "| ---- | ---- | ---- |",
        *rows,
        "",
    ])


def main():
    """Write the page, or with --check compare it against the committed file."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="fail if the committed page is stale")
    args = ap.parse_args()
    try:
        page = render()
    except ValueError as e:
        print(f"gen_file_map: {e}", file=sys.stderr)
        return 1
    if args.check:
        if not OUT.exists() or OUT.read_text(encoding="utf-8") != page:
            print(f"gen_file_map: {OUT.relative_to(ROOT)} is stale; "
                  "run `python3 tools/gen_file_map.py` and commit the result", file=sys.stderr)
            return 1
        return 0
    OUT.write_text(page, encoding="utf-8")
    return 0


if __name__ == "__main__":
    sys.exit(main())
