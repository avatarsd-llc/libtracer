/**
 * @file
 * @brief Umbrella header for the libtracer protocol-v1 reference implementation — the L0
 *        substrate, L1 views, the L2/L3 wire codec, the L4 graph runtime and its forwarding
 *        plane, and the UDP/TCP/loopback transports.
 *
 * SPDX-License-Identifier: Apache-2.0
 * SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC
 *
 * Including this header pulls in every layer. A translation unit that needs one layer includes
 * that layer's header directly. The opt-in pieces are deliberately absent and are included by
 * name: the WebSocket, CAN, QUIC and WebTransport transports, the GPU device backend (now a
 * `cpp/backends/` tier module, docs/adr/0024), the lazy decode tier, and the ACL policy seam —
 * each carries dependencies a minimal node should not pay for.
 */
#pragma once

#include "libtracer/common/conn_spec.hpp"
#include "libtracer/common/transport_vertex.hpp"
#include "libtracer/core/backend.hpp"
#include "libtracer/core/child_registry.hpp"
#include "libtracer/core/crc.hpp"
#include "libtracer/core/error.hpp"
#include "libtracer/core/frame.hpp"
#include "libtracer/core/fwd_router.hpp"
#include "libtracer/core/graph.hpp"
#include "libtracer/core/mem_borrowed.hpp"
#include "libtracer/core/mem_heap.hpp"
#include "libtracer/core/mem_pool.hpp"
#include "libtracer/core/op_resolve.hpp"
#include "libtracer/core/path.hpp"
#include "libtracer/core/rope.hpp"
#include "libtracer/core/segment.hpp"
#include "libtracer/core/status.hpp"
#include "libtracer/core/tlv.hpp"
#include "libtracer/core/tlv_arena.hpp"
#include "libtracer/core/transport.hpp"
#include "libtracer/core/vertex.hpp"
#include "libtracer/core/view.hpp"
#include "libtracer/loopback.hpp"
#include "libtracer/tcp/transport_tcp.hpp"
#include "libtracer/udp/transport_udp.hpp"
