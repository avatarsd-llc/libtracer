// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The MCP server: JSON-RPC 2.0 over stdio, newline-delimited, serving `initialize`,
 * `ping`, `tools/list` and `tools/call`.
 *
 * It carries no libtracer protocol code: every tool is a call on `@avatarsd-llc/libtracer-client`.
 */

import type { Readable, Writable } from 'node:stream';
import { checkCaps } from './config.js';
import type { ServerConfig } from './config.js';
import { CapError, ConnectionRegistry } from './connections.js';
import type { Connection } from './connections.js';
import { MeasureBudget } from './measure.js';
import { renderError } from './render.js';
import { TOOLS } from './tools.js';
import type { ToolContext, ToolDef } from './tools.js';

/** @brief The MCP protocol revisions this server speaks, newest first. */
export const PROTOCOL_VERSIONS = ['2025-06-18', '2025-03-26', '2024-11-05'] as const;

/** @brief The longest JSON-RPC line the stdio loop accepts, in bytes. */
export const MAX_LINE_BYTES = 1 << 20;

/** @brief A JSON-RPC 2.0 message as received. */
export interface JsonRpcMessage {
  /** @brief Always `"2.0"`. */
  jsonrpc?: string;
  /** @brief Present on a request, absent on a notification. */
  id?: string | number | null;
  /** @brief The method. */
  method?: string;
  /** @brief The parameters. */
  params?: Record<string, unknown>;
}

/** @brief The libtracer MCP server: a tool table over a registry of named connections. */
export class LibtracerMcpServer {
  /** @brief The configuration it was started with. */
  readonly config: ServerConfig;
  /** @brief The named connections every tool call reaches. */
  readonly connections: ConnectionRegistry;
  private readonly tools = new Map<string, ToolDef>();
  private readonly context: ToolContext;
  private readonly version: string;
  /** @brief Aborts every call in progress when the server stops. */
  private readonly stopping = new AbortController();
  private readonly closers: (() => Promise<void> | void)[] = [];

  /**
   * @brief A server with the built-in tools and no connections.
   * @throws {RangeError} when a cap would switch its bound off (see {@link checkCaps})
   * @param config  the configuration
   * @param version the version reported in `initialize`
   */
  constructor(config: ServerConfig, version = '0.0.0') {
    checkCaps(config.caps);
    this.config = config;
    this.version = version;
    this.connections = new ConnectionRegistry(config);
    const connections = this.connections;
    this.context = {
      config,
      connections,
      budget: new MeasureBudget(config.caps),
      connection(args: Record<string, unknown>): Connection {
        const name = args.connection;
        const conn = typeof name === 'string' ? connections.get(name) : undefined;
        if (!conn) throw new CapError(`no open connection ${JSON.stringify(name)}; call connect first`);
        return conn;
      },
    };
    for (const t of TOOLS) this.register(t);
  }

  /**
   * @brief Add a tool. A module that extends the server (stream bridges, say) registers its tools
   * here; they reach the same connections and configuration through the {@link ToolContext}.
   * @throws {RangeError} when a tool of that name exists
   */
  register(tool: ToolDef): void {
    if (this.tools.has(tool.name)) throw new RangeError(`tool ${tool.name} is already registered`);
    this.tools.set(tool.name, tool);
  }

  /**
   * @brief Answer one JSON-RPC message. Resolves to the response, or `null` for a notification:
   * a message without an id is never answered and runs no tool.
   * @param msg    the message
   * @param signal aborts when the request is cancelled
   */
  async handle(msg: JsonRpcMessage, signal?: AbortSignal): Promise<object | null> {
    const valid = msg !== null && typeof msg === 'object' && msg.jsonrpc === '2.0' && typeof msg.method === 'string';
    const id = valid ? msg.id : null;
    const isRequest = id !== undefined && id !== null;
    const reply = (result: object) => ({ jsonrpc: '2.0', id, result });
    const fail = (code: number, message: string) => ({ jsonrpc: '2.0', id: id ?? null, error: { code, message } });
    if (!valid) return fail(-32600, 'invalid request');
    if (!isRequest) return null;
    switch (msg.method) {
      case 'initialize': {
        const asked = msg.params?.protocolVersion;
        const protocolVersion = (PROTOCOL_VERSIONS as readonly unknown[]).includes(asked) ? asked : PROTOCOL_VERSIONS[0];
        return reply({
          protocolVersion,
          capabilities: { tools: { listChanged: false } },
          serverInfo: { name: 'libtracer-mcp', version: this.version },
          instructions: this.config.allowWrite
            ? 'Writing tools are enabled (--allow-write). The graph ACL still applies.'
            : 'Read-only: write, subscribe, unsubscribe, probe and burst are refused. Restart with --allow-write to enable them.',
        });
      }
      case 'ping':
        return reply({});
      case 'tools/list':
        return reply({
          tools: [...this.tools.values()].map((t) => ({ name: t.name, description: t.description, inputSchema: t.inputSchema })),
        });
      case 'tools/call':
        return reply(await this.call(String(msg.params?.name), (msg.params?.arguments as Record<string, unknown>) ?? {}, signal));
      default:
        return fail(-32601, `method ${msg.method} not found`);
    }
  }

  /**
   * @brief Run one tool; a refusal or node error is an `isError` result, as the node sent it. A
   * result whose JSON is over `maxResultBytes` is replaced by a `truncated` marker with its size.
   */
  private async call(name: string, args: Record<string, unknown>, signal?: AbortSignal): Promise<object> {
    const tool = this.tools.get(name);
    const cap = this.config.caps.maxResultBytes;
    const result = (isError: boolean, full: object) => {
      let body = full;
      let text = JSON.stringify(body);
      const bytes = Buffer.byteLength(text);
      if (bytes > cap) {
        body = { truncated: true, resultBytes: bytes, maxResultBytes: cap, isError, note: 'the result was over LIBTRACER_MCP_MAX_RESULT_BYTES; ask for less' };
        text = JSON.stringify(body);
      }
      return { content: [{ type: 'text', text }], structuredContent: body, isError };
    };
    if (!tool) return result(true, { error: { source: 'server', message: `no tool ${name}` } });
    if (tool.writes && !this.config.allowWrite) {
      return result(true, { error: { source: 'server', message: `${name} writes to the graph; the server is read-only (start it with --allow-write)` } });
    }
    // One signal that aborts on either: the request's cancellation or the server stopping.
    const both = new AbortController();
    const abort = () => both.abort();
    for (const s of [this.stopping.signal, signal]) {
      if (s?.aborted) both.abort();
      else s?.addEventListener('abort', abort, { once: true });
    }
    try {
      return result(false, await tool.run(this.context, args, both.signal));
    } catch (err) {
      return result(true, { error: renderError(err, err instanceof CapError) });
    } finally {
      this.stopping.signal.removeEventListener('abort', abort);
      signal?.removeEventListener('abort', abort);
    }
  }

  /**
   * @brief Run @p fn when the server closes, before its connections close. A module that holds
   * state beyond one connection (launched processes, say) releases it here.
   */
  onClose(fn: () => Promise<void> | void): void {
    this.closers.push(fn);
  }

  /** @brief Stop every call in progress, run the {@link LibtracerMcpServer.onClose} hooks, and close every connection. */
  async close(): Promise<void> {
    this.stopping.abort();
    for (const fn of this.closers.splice(0)) await fn();
    await this.connections.closeAll('server stopped');
  }
}

/**
 * @brief Serve @p server on a newline-delimited JSON-RPC stream until @p input ends.
 *
 * Requests run concurrently, so a slow call on one connection never holds up another; each
 * response is written when it is ready. A `notifications/cancelled` naming a request still in
 * flight suppresses its response and aborts its signal (MCP cancellation): a `probe` or `burst`
 * stops writing at once, and a single request already sent runs to its own end. A line longer than {@link MAX_LINE_BYTES} is
 * refused and discarded, so the input buffer stays bounded.
 */
export function serveStdio(server: LibtracerMcpServer, input: Readable, output: Writable): Promise<void> {
  const send = (msg: object) => output.write(JSON.stringify(msg) + '\n');
  let buf = '';
  let discarding = false;
  // Requests in flight, by JSON-encoded id: an entry exists only while its request runs.
  const inFlight = new Map<string, { cancelled: boolean; abort: AbortController }>();
  const onLine = (line: string) => {
    if (line.trim() === '') return;
    let msg: JsonRpcMessage;
    try {
      msg = JSON.parse(line);
    } catch {
      send({ jsonrpc: '2.0', id: null, error: { code: -32700, message: 'parse error' } });
      return;
    }
    if (msg !== null && typeof msg === 'object' && msg.method === 'notifications/cancelled') {
      const state = inFlight.get(JSON.stringify(msg.params?.requestId ?? null));
      if (state) {
        state.cancelled = true;
        state.abort.abort();
      }
      return;
    }
    const hasId = msg !== null && typeof msg === 'object' && msg.id !== undefined && msg.id !== null;
    const key = hasId ? JSON.stringify(msg.id) : null;
    const state = { cancelled: false, abort: new AbortController() };
    if (key !== null && msg.method !== 'initialize') inFlight.set(key, state);
    const done = (r: object | null) => {
      if (key !== null && inFlight.get(key) === state) inFlight.delete(key);
      if (r && !state.cancelled) send(r);
    };
    server.handle(msg, state.abort.signal).then(done, (err) =>
      done({ jsonrpc: '2.0', id: hasId ? msg.id : null, error: { code: -32603, message: String(err) } }),
    );
  };
  return new Promise((resolve) => {
    input.setEncoding('utf8');
    input.on('data', (chunk: string) => {
      buf += chunk;
      let nl: number;
      while ((nl = buf.indexOf('\n')) !== -1) {
        const line = buf.slice(0, nl);
        buf = buf.slice(nl + 1);
        if (discarding) discarding = false;
        else onLine(line);
      }
      if (buf.length > MAX_LINE_BYTES) {
        if (!discarding) send({ jsonrpc: '2.0', id: null, error: { code: -32600, message: `request over ${MAX_LINE_BYTES} bytes` } });
        discarding = true;
        buf = '';
      }
    });
    input.on('end', () => {
      if (!discarding && buf.length > 0) onLine(buf);
      server.close().then(resolve, resolve);
    });
  });
}
