// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The tool set: one entry per tool, each one client call (`describe` and a `write` with
 * no `type` are two reads and a write; `probe` and `burst` are runs of them).
 *
 * The set is finite because the spec is: read and write on a path (subscribing is a write to
 * `:subscribers[]`), the frozen v1 field set, and a closed TLV registry.
 */

import { DELIVERY_DURABILITY_REQUEST, encodeValue, FwdError } from '@avatarsd-llc/libtracer-client';
import type { Tlv } from '@avatarsd-llc/libtracer';
import type { ServerConfig } from './config.js';
import { CapError } from './errors.js';
import { collectElement } from './connections.js';
import type { Connection, ConnectionRegistry } from './connections.js';
import { burst, probe } from './measure.js';
import type { BurstArgs, MeasureBudget, ProbeArgs } from './measure.js';
import { checkHost } from './policy.js';
import { encodeLeaf, LEAF_TYPES, renderError, renderTlv, schemaWriteType } from './render.js';
import type { LeafType } from './render.js';

/** @brief What a tool's handler can reach. */
export interface ToolContext {
  /** @brief The server configuration. */
  readonly config: ServerConfig;
  /** @brief The named connections. */
  readonly connections: ConnectionRegistry;
  /** @brief The server-wide probe/burst budget. */
  readonly budget: MeasureBudget;
  /**
   * @brief The open connection named by the call's `connection` argument.
   * @throws {CapError} when none is open under that name
   */
  connection(args: Record<string, unknown>): Connection;
}

/** @brief One tool: its MCP listing and its handler. */
export interface ToolDef {
  /** @brief The tool name. */
  readonly name: string;
  /** @brief What it does, for the agent. */
  readonly description: string;
  /** @brief JSON Schema of its arguments. */
  readonly inputSchema: Record<string, unknown>;
  /** @brief Whether it writes to a graph: refused unless the server runs with `--allow-write`. */
  readonly writes: boolean;
  /**
   * @brief Run it; the resolved object is the result. A throw is the error result. @p signal
   * aborts when the call is cancelled or the server stops; a long-running tool stops on it.
   */
  run(ctx: ToolContext, args: Record<string, unknown>, signal: AbortSignal): Promise<object>;
}

const connection = { type: 'string', description: 'The connection name given at connect.' };

const path = { type: 'string', description: 'A vertex path, such as /sensor/temp.' };

/** @brief A string argument, or a thrown refusal naming it. */
export function str(args: Record<string, unknown>, key: string, optional = false): string {
  const v = args[key];
  if (v === undefined && optional) return '';
  if (typeof v !== 'string' || v.length === 0) throw new CapError(`argument ${key} must be a non-empty string`);
  return v;
}

/** @brief Check a field selector argument starts with `:`. */
function field(args: Record<string, unknown>): string {
  const f = str(args, 'field', true);
  if (f !== '' && !f.startsWith(':')) throw new CapError('field must start with ":" (for example ":schema")');
  return f;
}

/** @brief @p tlv rendered within every render cap. */
function render(ctx: ToolContext, tlv: Tlv) {
  const c = ctx.config.caps;
  return renderTlv(tlv, c.maxRenderBytes, c.maxRenderNodes, c.maxRenderDepth);
}

/** @brief A read of @p sel on @p p, or its error, as a result member. */
async function readOrError(conn: Connection, ctx: ToolContext, p: string, sel: string): Promise<object> {
  try {
    return { ok: render(ctx, await conn.client.readField(p, sel, conn.deadline())) };
  } catch (err) {
    return { error: renderError(err, false) };
  }
}

/** @brief The tools, in listing order. */
export const TOOLS: readonly ToolDef[] = [
  {
    name: 'connect',
    description:
      'Open a named connection to a libtracer node over WebSocket (ws:// or wss://). Only hosts the operator listed in allowedEndpoints (the --config file) can be dialled, loopback included. Connecting under a name already open replaces that connection and clears its subscriptions. A URL carrying a user or password is refused.',
    inputSchema: {
      type: 'object',
      properties: {
        name: { type: 'string', description: 'A name for this connection; every other tool takes it.' },
        url: { type: 'string', description: 'The node endpoint, for example ws://127.0.0.1:9000.' },
      },
      required: ['name', 'url'],
    },
    writes: false,
    async run(ctx, args) {
      const name = str(args, 'name');
      const url = str(args, 'url');
      let parsed: URL;
      try {
        parsed = new URL(url);
      } catch {
        throw new CapError(`url ${JSON.stringify(url)} is not a URL`);
      }
      if (parsed.protocol !== 'ws:' && parsed.protocol !== 'wss:') throw new CapError('url must be ws:// or wss://');
      if (parsed.username || parsed.password) throw new CapError('url must not carry credentials');
      // The port dialled: the URL's own, or the scheme's default (ws 80, wss 443).
      const port = parsed.port === '' ? (parsed.protocol === 'wss:' ? 443 : 80) : Number(parsed.port);
      checkHost(ctx.config.policy, parsed.hostname, false, 'connect', port);
      const conn = await ctx.connections.open(name, url);
      return { connection: conn.name, url: conn.url, open: ctx.connections.list().map((c) => c.name) };
    },
  },
  {
    name: 'list',
    description: 'The children of a path: a read of its :children[] field.',
    inputSchema: { type: 'object', properties: { connection, path }, required: ['connection', 'path'] },
    writes: false,
    async run(ctx, args) {
      const p = str(args, 'path');
      // The root is no segments; the client's string form needs at least one.
      const c = ctx.connection(args);
      const tlv = await c.client.readField(p === '/' ? [] : p, ':children[]', c.deadline());
      return { children: render(ctx, tlv) };
    },
  },
  {
    name: 'read',
    description:
      'Read a vertex value, or one of its fields: :schema, :acl, :settings (or :settings.<name>), :subscribers[], :identity, :children[], :stats.<class>.<name>.',
    inputSchema: {
      type: 'object',
      properties: { connection, path, field: { type: 'string', description: 'A field selector starting with ":"; omit for the value.' } },
      required: ['connection', 'path'],
    },
    writes: false,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const p = str(args, 'path');
      const f = field(args);
      const tlv = f === '' ? await conn.client.read(p, conn.deadline()) : await conn.client.readField(p, f, conn.deadline());
      return { path: p, field: f || null, value: render(ctx, tlv) };
    },
  },
  {
    name: 'write',
    description: `Write a value to a vertex, or to a writable field. The value is typed: give type (${LEAF_TYPES.join(', ')}), or omit it to take the write type from the vertex :schema intent document. Little-endian; bytes is hex; 64-bit integers may be decimal strings.`,
    inputSchema: {
      type: 'object',
      properties: {
        connection,
        path,
        field: { type: 'string', description: 'A writable field selector starting with ":"; omit for the value.' },
        type: { type: 'string', enum: [...LEAF_TYPES] },
        value: { description: 'The value: a number, string, boolean, or hex string for bytes.' },
      },
      required: ['connection', 'path', 'value'],
    },
    writes: true,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const p = str(args, 'path');
      const f = field(args);
      let type = args.type as LeafType | undefined;
      let typeFrom = 'argument';
      if (type === undefined) {
        const declared = schemaWriteType(await conn.client.readField(p, ':schema', conn.deadline()));
        if (declared === null) throw new CapError(`${p}:schema declares no write type; pass type`);
        type = declared;
        typeFrom = ':schema';
      } else if (!(LEAF_TYPES as readonly string[]).includes(type)) {
        throw new CapError(`type must be one of ${LEAF_TYPES.join(', ')}`);
      }
      let bytes: Uint8Array;
      try {
        bytes = encodeLeaf(type, args.value);
      } catch (err) {
        throw new CapError((err as Error).message);
      }
      const value = encodeValue(bytes);
      let answer = null;
      if (f === '') await conn.client.write(p, value, conn.deadline());
      else answer = await conn.client.writeField(p, f, value, conn.deadline());
      return {
        path: p,
        field: f || null,
        type,
        typeFrom,
        bytes: bytes.length,
        acknowledged: true,
        answer: answer ? render(ctx, answer) : null,
      };
    },
  },
  {
    name: 'subscribe',
    description:
      'Subscribe to a producer path (a write of a SUBSCRIBER to its :subscribers[]). Deliveries are buffered on the server, up to a fixed count; when full the oldest is dropped and counted. Read them with collect.',
    inputSchema: {
      type: 'object',
      properties: { connection, path, latch: { type: 'boolean', description: 'Ask the producer for its current value first (durability request).' } },
      required: ['connection', 'path'],
    },
    writes: true,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const p = str(args, 'path');
      const release = conn.reserveSubscription(); // before the first await
      try {
        const id = conn.mintId();
        const buffer = conn.newBuffer();
        const handle = await conn.client.subscribe(
          p,
          (_value, tlv) => buffer.push(conn.retain(tlv, process.hrtime.bigint())),
          { ...conn.deadline(), ...(args.latch === true ? { deliveryPolicy: DELIVERY_DURABILITY_REQUEST } : {}) },
        );
        if (conn.closed !== null) {
          buffer.release();
          throw new CapError(`connection ${conn.name} closed: ${conn.closed}`);
        }
        conn.subscriptions.set(id, { id, path: p, handle, buffer });
        return { subscription: id, path: p, entry: handle.entry, buffer: ctx.config.caps.subscriptionBuffer, bufferBytes: ctx.config.caps.subscriptionBufferBytes };
      } finally {
        release();
      }
    },
  },
  {
    name: 'unsubscribe',
    description: 'Clear a subscription: the producer entry is cleared and the server buffer freed. A node refusal is returned as sent.',
    inputSchema: {
      type: 'object',
      properties: { connection, subscription: { type: 'string', description: 'The id subscribe returned.' } },
      required: ['connection', 'subscription'],
    },
    writes: true,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const id = str(args, 'subscription');
      const sub = conn.subscriptions.get(id);
      if (!sub) throw new CapError(`no subscription ${id} on connection ${conn.name}`);
      const uncollected = sub.buffer.take().values.length;
      // Nothing more is buffered from here on, whatever the node answers.
      sub.buffer.release();
      try {
        await sub.handle.unsubscribe(conn.deadline());
      } catch (err) {
        // The node answered: the client has detached, so the id goes. With no answer (a deadline,
        // the link down, which the client raises as a local TRANSPORT_DOWN) the entry may still be
        // live, so the id stays for a retry; it holds no buffer and still counts against the
        // subscription cap.
        if (err instanceof FwdError && !err.local && conn.subscriptions.get(id) === sub) conn.subscriptions.delete(id);
        throw err;
      }
      if (conn.subscriptions.get(id) === sub) conn.subscriptions.delete(id);
      return { subscription: id, cleared: true, uncollected };
    },
  },
  {
    name: 'collect',
    description: 'What a subscription received since the last collect, oldest first, with the count dropped because the buffer was full.',
    inputSchema: {
      type: 'object',
      properties: { connection, subscription: { type: 'string', description: 'The id subscribe returned.' } },
      required: ['connection', 'subscription'],
    },
    writes: false,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const id = str(args, 'subscription');
      const sub = conn.subscriptions.get(id);
      if (!sub) throw new CapError(`no subscription ${id} on connection ${conn.name}`);
      // Each value is charged at the exact JSON of its element plus a comma (`retain`), so what
      // fits is the cap less the measured envelope: this result with an empty list. The rest stays
      // queued, with `more`. A value over that budget alone is returned by size, never cut away.
      const head = {
        subscription: id,
        path: sub.path,
        more: false,
        dropped: sub.buffer.dropped,
        droppedTotal: sub.buffer.droppedTotal,
        receivedTotal: sub.buffer.receivedTotal,
        clock: 'process.hrtime.bigint (monotonic, ns)',
      };
      const envelope = Buffer.byteLength(JSON.stringify({ ...head, values: [] }));
      const budget = Math.max(1, ctx.config.caps.maxResultBytes - envelope);
      const taken = sub.buffer.take(budget);
      const values = taken.values.map((r) =>
        r.bytes > budget ? { atNs: r.atNs.toString(), truncated: true, bytes: r.bytes } : collectElement(r.atNs, r.rendered),
      );
      return {
        ...head,
        values,
        more: taken.more,
      };
    },
  },
  {
    name: 'describe',
    description:
      'The :schema and the :acl of a path, each as the node answered it (a refusal is returned in its place). The node does not project the caller\'s effective rights; the :acl lists the entries it holds.',
    inputSchema: { type: 'object', properties: { connection, path }, required: ['connection', 'path'] },
    writes: false,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const p = str(args, 'path');
      const [schema, acl] = await Promise.all([readOrError(conn, ctx, p, ':schema'), readOrError(conn, ctx, p, ':acl')]);
      return { path: p, schema, acl };
    },
  },
  {
    name: 'stats',
    description:
      'One statistics seam of the node (a read of <path>:stats.<class>.<name>; node-scoped, so any vertex path answers the same). Classes include mem.control, mem.ring, graph.delivery, router.drops and link.<child>. An unpublished seam answers SCHEMA_NOT_FOUND.',
    inputSchema: {
      type: 'object',
      properties: { connection, path, seam: { type: 'string', description: 'The seam, for example router.drops.' } },
      required: ['connection', 'path', 'seam'],
    },
    writes: false,
    async run(ctx, args) {
      const conn = ctx.connection(args);
      const p = str(args, 'path');
      const seam = str(args, 'seam');
      const tlv = await conn.client.readField(p, `:stats.${seam}`, conn.deadline());
      return { seam, value: render(ctx, tlv) };
    },
  },
  {
    name: 'probe',
    description:
      'Round-trip latency to a path: N acknowledged writes (or reads) of S bytes, one at a time and never faster than the required rate. Returns min/p50/p99/max in ns (warm-up samples apart), failures by code, the clock and what the span includes. Caps are server settings; over a cap is refused.',
    inputSchema: {
      type: 'object',
      properties: {
        connection,
        path,
        count: { type: 'integer', minimum: 1 },
        size: { type: 'integer', minimum: 1, description: 'Payload bytes per write; for reads, the bytes reserved against the in-flight cap.' },
        mode: { type: 'string', enum: ['write', 'read'] },
        rate: { type: 'integer', minimum: 1, description: 'Most operations per second, at most the server rate cap (shared with every run in progress). Required.' },
      },
      required: ['connection', 'path', 'count', 'size', 'rate'],
    },
    writes: true,
    async run(ctx, args, signal) {
      return probe(ctx.connection(args), ctx.budget, ctx.config.caps, args as unknown as ProbeArgs, signal);
    },
  },
  {
    name: 'burst',
    description:
      'Throughput to a path: N writes of each size, paced at a required rate (bounded by the server rate cap and the in-flight byte cap) over a window of at most D seconds, one row per size. With returnPath, subscribes there for the run and counts deliveries. BACKPRESSURE is counted, never retried; the run stops at the first refusal of the path. Each row: sent = acknowledged + refused + failed.',
    inputSchema: {
      type: 'object',
      properties: {
        connection,
        path,
        count: { type: 'integer', minimum: 1 },
        sizes: { type: 'array', items: { type: 'integer', minimum: 8 }, description: 'For example [16, 64, 1024, 4096, 16384].' },
        rate: { type: 'integer', minimum: 1, description: 'Messages per second, at most the server rate cap. Required.' },
        durationS: { type: 'integer', minimum: 1 },
        returnPath: { type: 'string', description: 'A path to subscribe to for the run, usually the written path.' },
      },
      required: ['connection', 'path', 'count', 'sizes', 'rate'],
    },
    writes: true,
    async run(ctx, args, signal) {
      return burst(ctx.connection(args), ctx.budget, ctx.config.caps, args as unknown as BurstArgs, signal);
    },
  },
];
