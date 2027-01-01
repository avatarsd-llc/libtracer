// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief @avatarsd-llc/libtracer-mcp: an MCP server over the libtracer TypeScript client.
 *
 * Run it as `npx @avatarsd-llc/libtracer-mcp` (stdio). Embed it with {@link LibtracerMcpServer}
 * and {@link serveStdio}; extend it with {@link LibtracerMcpServer.register}, whose tools reach the
 * same named connections ({@link ConnectionRegistry}) and caps ({@link Caps}). The stream tools
 * ({@link registerStreamTools}) are one such extension; `libtracer-pipe` is the same bridge as a CLI.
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
export { Bridge, BridgeFolder, ENDPOINT_NAME, retained, openEndpoint, FRAMINGS, TIMESTAMPED_HEADER_BYTES, MAX_DATAGRAM_BYTES, CONNECT_DEADLINE_MS } from './bridge.js';
export type { Framing, BridgeOptions, BridgeStats } from './bridge.js';
export {
  policyFrom,
  checkEndpoint,
  insideWorkdir,
  checkLaunch,
  checkPipeline,
  CLOSED_POLICY,
  SHELL_META,
  OUTWARD,
  DEFAULT_GST_ELEMENTS,
  DEFAULT_GST_SOURCES,
  DEFAULT_GST_SINKS,
  STREAM_CONFIG_KEYS,
  BRIDGE_DIR,
  ALWAYS_BUILT,
  NETWORK_ELEMENT,
  REFUSED_PROPS,
  SAFE_STRING_PROPS,
  propertyClass,
  refuseText,
  splitGstArgs,
  GST_LAUNCH_OPTIONS,
  networkRefusal,
} from './stream-policy.js';
export type { StreamPolicy, ProgramRule, SandboxMode, GstElement, Wiring } from './stream-policy.js';
export { Runs, Run, Tail, bwrapArgs, SETPRIV, STDIO_LINGER_MS, RUN_LOG_ENTRIES, FINISHED_RUNS, CHECK_DEADLINE_MS } from './run.js';
export type { RunLogEntry } from './run.js';
export { StreamHub, streamTools, registerStreamTools } from './stream-tools.js';
export { renderTlv, renderError, encodeLeaf, schemaWriteType, hex, LEAF_TYPES, DEFAULT_RENDER_NODES, DEFAULT_RENDER_DEPTH } from './render.js';
export type { RenderedTlv, RenderedError, LeafType } from './render.js';
