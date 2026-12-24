/*
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Downstream consumer of the INSTALLED platform target alone (#3253): links
 * `libtracer::platform` and nothing else (see the sibling CMakeLists.txt). It builds the
 * wait module, whose adapter is compiled into the platform archive (the epoll wait on
 * linux), and includes the sync seam from the installed seam headers, so the build fails if
 * the exported platform archive, the core archive it links, or a seam header is not found.
 */
#include <cstdio>
#include <libtracer/platform/sync.hpp>
#include <libtracer/platform/wait.hpp>

int main() {
    tr::net::wait_module_t module;  // compiled: the platform's wait adapter
    tr::yield_thread();
    std::printf("find_package(libtracer) platform consume OK (%s)\n",
                module.ok() ? "wait module ready" : "wait module not ready");
    return module.ok() ? 0 : 1;
}
