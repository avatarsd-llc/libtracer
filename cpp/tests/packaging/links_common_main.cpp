/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Downstream consumer of the INSTALLED links/common module alone (#3252): links
 * `libtracer::links_common` and nothing else (see the sibling CMakeLists.txt). It
 * constructs the connection vertex with the slim ctor, a symbol compiled into
 * links/common (transport_vertex.cpp) that needs no link module, so the link fails if
 * the exported links/common archive, or the core archive it links, is not found.
 */
#include <cstdio>
#include <libtracer/common/transport_vertex.hpp>
#include <libtracer/core/fwd_router.hpp>
#include <libtracer/core/graph.hpp>
#include <libtracer/core/mem_heap.hpp>

int main() {
    tr::graph::graph_t g;
    tr::net::fwd_router_t router(g, tr::net::boot_epoch_t{1});
    const tr::net::transport_vertex_t net(g, router, "/net", &tr::mem::net_backend(),
                                          tr::net::slim_net);  // compiled: transport_vertex.cpp
    (void)net;
    std::printf("find_package(libtracer) links_common consume OK\n");
    return 0;
}
