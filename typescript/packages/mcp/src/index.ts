// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief @avatarsd-llc/libtracer-mcp: an MCP server over the libtracer TypeScript client.
 *
 * Run it as `npx @avatarsd-llc/libtracer-mcp` (stdio). Embed it with {@link LibtracerMcpServer}
 * and {@link serveStdio}; extend it with {@link LibtracerMcpServer.register}, whose tools reach the
 * same named connections ({@link ConnectionRegistry}) and caps ({@link Caps}).
 */

export { LibtracerMcpServer, serveStdio, PROTOCOL_VERSIONS, MAX_LINE_BYTES } from './server.js';
export type { JsonRpcMessage } from './server.js';
export { configFrom, checkCaps, DEFAULT_CAPS, CAP_ENV, BYTE_CAPS, MAX_RENDER_DEPTH_LIMIT } from './config.js';
export type { Caps, ServerConfig, DialFn, DialedLink } from './config.js';
export { Connection, ConnectionRegistry, DropOldest, CapError, retain, collectElement } from './connections.js';
export type { Received, OpenSubscription, CloseListener, Release } from './connections.js';
export { checkHost, parsePolicy, loadPolicy, EMPTY_POLICY, CONFIG_KEYS } from './policy.js';
export type { Policy } from './policy.js';
export { TOOLS, str } from './tools.js';
export type { ToolDef, ToolContext } from './tools.js';
export { dialWs, DIAL_DEADLINE_MS } from './dial.js';
export { CLOCK, SPAN, percentiles, probe, burst, MeasureBudget } from './measure.js';
export type { Percentiles, SplitLatency, ProbeArgs, BurstArgs } from './measure.js';
export { renderTlv, renderError, encodeLeaf, schemaWriteType, hex, LEAF_TYPES, DEFAULT_RENDER_NODES, DEFAULT_RENDER_DEPTH } from './render.js';
export type { RenderedTlv, RenderedError, LeafType } from './render.js';
