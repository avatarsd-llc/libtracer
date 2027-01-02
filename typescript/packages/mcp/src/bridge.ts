// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Stream bridges: a vertex's values moved to or from a byte endpoint, inside this
 * process. The bytes never pass through the agent; the tools only open, close and report.
 *
 * An **out** bridge subscribes to a path and writes each value to the endpoint; an **in** bridge
 * reads the endpoint and writes each value to a path. Both are bounded: an out bridge holds at
 * most `queue` values for a slow reader and drops the oldest, counted; an in bridge holds at
 * most `queue` writes unanswered, pauses its stream source past that (a datagram source drops,
 * counted), and counts the node's BACKPRESSURE, never retrying it.
 */

import { constants, fstatSync, lstatSync, mkdirSync, openSync, unlinkSync } from 'node:fs';
import { join } from 'node:path';
import { createSocket } from 'node:dgram';
import type { Socket as DgramSocket } from 'node:dgram';
import { createServer, connect, isIP, Socket } from 'node:net';
import type { Server } from 'node:net';
import type { Readable, Writable } from 'node:stream';
import type { Tlv } from '@avatarsd-llc/libtracer';
import { DELIVERY_DURABILITY_REQUEST, encodeValue, FWD_ERROR, FwdError } from '@avatarsd-llc/libtracer-client';
import type { LibtracerClient, RequestOptions } from '@avatarsd-llc/libtracer-client';
import { CapError } from './errors.js';
import { BRIDGE_DIR, checkEndpoint } from './stream-policy.js';
import type { StreamPolicy } from './stream-policy.js';

/** @brief How values are laid out on the endpoint. */
export type Framing = 'raw' | 'length' | 'timestamped';
/** @brief Every framing. */
export const FRAMINGS: readonly Framing[] = Object.freeze(['raw', 'length', 'timestamped']);
/**
 * @brief The `timestamped` header: u32 LE payload length, u64 LE capture time (the value's
 * absolute wire timestamp in ns, 0 when it carries none), u64 LE host receive time
 * (`process.hrtime.bigint()`, monotonic ns; ignored on the way in).
 */
export const TIMESTAMPED_HEADER_BYTES = 20;
/** @brief The largest payload one UDP datagram carries. */
export const MAX_DATAGRAM_BYTES = 65507;
/** @brief How long a `connect` endpoint waits for its peer, in ms. */
export const CONNECT_DEADLINE_MS = 5000;

/**
 * @brief The bytes @p v keeps alive: the whole buffer under it when that is its own (a WebSocket
 * message, a socket read), else its length (a view into Node's shared small-buffer pool, which
 * many values share). Queued and in-flight values are charged this, not their payload length.
 */
export function retained(v: Uint8Array): number {
  return v.buffer.byteLength > Buffer.poolSize ? Math.max(v.buffer.byteLength, v.length) : v.length;
}

/** @brief What a bridge is built from. */
export interface BridgeOptions {
  /** @brief Its id. */
  readonly id: string;
  /** @brief The client it reads or writes through. */
  readonly client: LibtracerClient;
  /** @brief A fresh deadline for each of its client calls, on the caller's clock. */
  readonly deadline: () => RequestOptions;
  /** @brief The vertex path. */
  readonly path: string;
  /** @brief `out`: path → endpoint; `in`: endpoint → path. */
  readonly direction: 'out' | 'in';
  /** @brief The framing. */
  readonly framing: Framing;
  /** @brief `raw` in-bridges on a stream: cut it into values of exactly this many bytes. Default: one value per read. */
  readonly frameBytes?: number;
  /** @brief Values held: queued for the reader (out), or written and unanswered (in). */
  readonly queue: number;
  /** @brief Payload bytes held the same way. Default: unbounded by bytes (the CLI); the server always sets it. */
  readonly queueBytes?: number;
  /** @brief Largest value moved, in bytes. */
  readonly maxFrameBytes: number;
  /** @brief The endpoint, as the caller named it. */
  readonly endpoint: string;
  /** @brief Out-bridges: close after this many values are written. */
  readonly limit?: number;
}

/** @brief What {@link Bridge.stats} reports. */
export interface BridgeStats {
  /** @brief The bridge id. */
  readonly bridge: string;
  /** @brief The vertex path. */
  readonly path: string;
  /** @brief `out` or `in`. */
  readonly direction: 'out' | 'in';
  /** @brief The endpoint. */
  readonly endpoint: string;
  /** @brief The framing. */
  readonly framing: Framing;
  /** @brief `open`, `waiting for a peer`, or why it closed. */
  readonly state: string;
  /** @brief Values moved: written to the endpoint (out) or acknowledged by the node (in). */
  readonly messages: number;
  /** @brief Payload bytes moved. */
  readonly bytes: number;
  /** @brief Values dropped: the oldest, for a slow reader (out), or a datagram over the in-flight bound (in). */
  readonly drops: number;
  /** @brief Writes the node answered BACKPRESSURE (in); never retried. */
  readonly backpressure: number;
  /** @brief Writes the node refused otherwise, a second peer, or a value too big to send. */
  readonly refusals: number;
  /** @brief Values queued (out) or in flight (in) now. */
  readonly held: number;
  /** @brief Values per second since the previous stats call (or the open). */
  readonly ratePerS: number;
  /** @brief The last refusal or endpoint error, or `null`. */
  readonly lastError: string | null;
}

/** @brief Where an out-bridge writes. */
interface Sink {
  write(parts: Uint8Array[]): boolean;
  onDrain(cb: () => void): void;
  end(cb: () => void): void;
  close(): void;
}

/** @brief One stream bridge. */
export class Bridge {
  /** @brief The options it was built with. */
  readonly opts: BridgeOptions;
  /** @brief Why it closed, or `null` while open. */
  closed: string | null = null;
  /** @brief Resolves with the close cause once it closes. */
  readonly done: Promise<string>;
  private resolveDone!: (cause: string) => void;
  private messages = 0;
  private bytes = 0;
  private drops = 0;
  private backpressure = 0;
  private refusals = 0;
  private lastError: string | null = null;
  private peer = false;
  private queue: { parts: Uint8Array[]; charge: number }[] = [];
  private queuedBytes = 0;
  private inFlightBytes = 0;
  private sink: Sink | null = null;
  private blocked = false;
  private pauseSource: ((paused: boolean) => void) | null = null;
  private closeSource: (() => void) | null = null;
  private datagram = false;
  private paused = false;
  private ended = false;
  private inFlight = 0;
  private pending: Buffer[] = [];
  private pendingBytes = 0;
  private unsubscribe: ((opts?: RequestOptions) => Promise<void>) | null = null;
  private readonly cleanups: (() => void)[] = [];
  private rateAt = process.hrtime.bigint();
  private rateMessages = 0;

  /** @brief A bridge with no endpoint attached yet. */
  constructor(opts: BridgeOptions) {
    this.opts = opts;
    this.done = new Promise((r) => (this.resolveDone = r));
  }

  /** @brief Out-bridges: subscribe to the path. Values queue until a reader is attached. */
  async subscribe(latch = false): Promise<void> {
    const sub = await this.opts.client.subscribe(this.opts.path, (value, tlv) => this.deliver(value, tlv), {
      ...this.opts.deadline(),
      ...(latch ? { deliveryPolicy: DELIVERY_DURABILITY_REQUEST } : {}),
    });
    this.unsubscribe = sub.unsubscribe;
    if (this.closed !== null) await this.unsubscribe(this.opts.deadline()).catch(() => undefined);
  }

  /** @brief Run @p fn when the bridge closes (an endpoint's own cleanup). */
  onClose(fn: () => void): void {
    if (this.closed !== null) fn();
    else this.cleanups.push(fn);
  }

  /**
   * @brief Attach a byte stream as the endpoint: the reader (out) or the source (in). A bridge
   * has one peer; a second is refused, counted, and destroyed.
   * @returns whether it was attached
   */
  attachStream(s: Readable | Writable): boolean {
    if (!this.claimPeer()) {
      s.destroy();
      return false;
    }
    (s as unknown as NodeJS.EventEmitter).on('error', (err: NodeJS.ErrnoException) => this.close(err.code === 'EPIPE' ? 'the reader closed' : `endpoint error: ${err.message}`));
    if (this.opts.direction === 'out') {
      const w = s as Writable;
      this.sink = {
        write: (parts) => {
          w.cork();
          let ok = true;
          for (const p of parts) ok = w.write(p);
          w.uncork();
          return ok;
        },
        onDrain: (cb) => w.once('drain', cb),
        end: (cb) => w.end(cb),
        close: () => w.destroy(),
      };
      w.on('close', () => this.close('the reader closed'));
      this.pump();
    } else {
      const r = s as Readable;
      this.pauseSource = (p) => (p ? r.pause() : r.resume());
      this.closeSource = () => r.destroy();
      r.on('data', (chunk: Buffer) => this.receive(chunk));
      r.on('end', () => this.sourceEnded());
      r.on('close', () => this.sourceEnded());
    }
    return true;
  }

  /** @brief Attach a UDP socket: out-bridges send each value to @p to as one datagram; in-bridges take each datagram received. */
  attachDatagram(sock: DgramSocket, to: { host: string; port: number } | null): void {
    this.claimPeer();
    this.datagram = true;
    sock.on('error', (err) => this.close(`endpoint error: ${err.message}`));
    this.onClose(() => sock.close());
    if (this.opts.direction === 'out' && to) {
      let sending = 0;
      let waiter: (() => void) | null = null;
      this.sink = {
        write: (parts) => {
          const size = parts.reduce((n, p) => n + p.length, 0);
          if (size > MAX_DATAGRAM_BYTES) {
            this.refuse(`a ${size}-byte value does not fit one datagram (${MAX_DATAGRAM_BYTES})`);
            return true;
          }
          sending++;
          sock.send(parts, to.port, to.host, () => {
            sending--;
            const w = waiter;
            waiter = null;
            w?.();
          });
          return sending < 8;
        },
        onDrain: (cb) => (waiter = cb),
        end: (cb) => cb(),
        close: () => undefined,
      };
      this.pump();
    } else {
      this.pauseSource = () => undefined;
      this.closeSource = () => undefined;
      sock.on('message', (m) => this.receive(m));
    }
  }

  /** @brief The counters, and the rate since the previous call. */
  stats(): BridgeStats {
    const now = process.hrtime.bigint();
    const dt = Number(now - this.rateAt) / 1e9;
    const rate = dt > 0 ? (this.messages - this.rateMessages) / dt : 0;
    this.rateAt = now;
    this.rateMessages = this.messages;
    const { id, path, direction, endpoint, framing } = this.opts;
    return {
      bridge: id,
      path,
      direction,
      endpoint,
      framing,
      state: this.closed ?? (this.peer ? 'open' : 'waiting for a peer'),
      messages: this.messages,
      bytes: this.bytes,
      drops: this.drops,
      backpressure: this.backpressure,
      refusals: this.refusals,
      held: direction === 'out' ? this.queue.length : this.inFlight,
      ratePerS: Math.round(rate * 10) / 10,
      lastError: this.lastError,
    };
  }

  /** @brief Close the endpoint and, for an out-bridge, clear the subscription. Idempotent. */
  async close(cause: string): Promise<void> {
    if (this.closed !== null) return;
    this.closed = cause;
    this.queue = [];
    this.queuedBytes = 0;
    this.sink?.close();
    this.closeSource?.();
    for (const fn of this.cleanups.splice(0)) fn();
    if (this.unsubscribe) await this.unsubscribe(this.opts.deadline()).catch((err: Error) => (this.lastError = `unsubscribe: ${err.message}`));
    this.resolveDone(cause);
  }

  private claimPeer(): boolean {
    if (this.peer) {
      this.refuse('a second peer was refused: a bridge has one');
      return false;
    }
    this.peer = true;
    return true;
  }

  private refuse(why: string): void {
    this.refusals++;
    this.lastError = why;
  }

  /** @brief Out: frame a delivered value and queue it, dropping the oldest when full. */
  private deliver(value: Uint8Array, tlv: Tlv): void {
    if (this.closed !== null || (this.opts.limit !== undefined && this.messages + this.queue.length >= this.opts.limit)) return;
    const { framing } = this.opts;
    let parts: Uint8Array[] = [value];
    if (framing !== 'raw') {
      const h = Buffer.allocUnsafe(framing === 'length' ? 4 : TIMESTAMPED_HEADER_BYTES);
      h.writeUInt32LE(value.length, 0);
      if (framing === 'timestamped') {
        const ts = tlv.trailer?.ts;
        h.writeBigUInt64LE(ts && !ts.relative ? BigInt.asUintN(64, ts.value) : 0n, 4);
        h.writeBigUInt64LE(process.hrtime.bigint(), 12);
      }
      parts = [h, value];
    }
    const bytesCap = this.opts.queueBytes ?? Infinity;
    const charge = retained(value) + (parts.length > 1 ? parts[0].length : 0);
    if (charge > bytesCap) {
      this.drops++;
      return;
    }
    while (this.queue.length >= Math.max(1, this.opts.queue) || (this.queue.length > 0 && this.queuedBytes + charge > bytesCap)) {
      this.queuedBytes -= (this.queue.shift() as { charge: number }).charge;
      this.drops++;
    }
    this.queue.push({ parts, charge });
    this.queuedBytes += charge;
    this.pump();
  }

  /** @brief Out: write queued values until the reader pushes back. */
  private pump(): void {
    while (this.sink && !this.blocked && this.queue.length > 0 && this.closed === null) {
      const { parts, charge } = this.queue.shift() as { parts: Uint8Array[]; charge: number };
      this.queuedBytes -= charge;
      const ok = this.sink.write(parts);
      this.messages++;
      this.bytes += parts[parts.length - 1].length;
      if (this.opts.limit !== undefined && this.messages >= this.opts.limit) {
        this.sink.end(() => void this.close('count reached'));
        return;
      }
      if (!ok) {
        this.blocked = true;
        this.sink.onDrain(() => {
          this.blocked = false;
          this.pump();
        });
      }
    }
  }

  /** @brief In: cut received bytes into values and write each. */
  private receive(chunk: Buffer): void {
    if (this.closed !== null) return;
    const { framing, frameBytes, maxFrameBytes } = this.opts;
    if (framing === 'raw' && (this.datagram || frameBytes === undefined)) {
      for (let at = 0; at < chunk.length; at += maxFrameBytes) this.send(chunk.subarray(at, at + maxFrameBytes), undefined);
      return;
    }
    this.pending.push(chunk);
    this.pendingBytes += chunk.length;
    for (;;) {
      let header = 0;
      let len = frameBytes ?? 0;
      let ts: bigint | undefined;
      if (framing !== 'raw') {
        header = framing === 'length' ? 4 : TIMESTAMPED_HEADER_BYTES;
        if (this.pendingBytes < header) return;
        const h = this.head(header);
        len = h.readUInt32LE(0);
        if (framing === 'timestamped') ts = h.readBigUInt64LE(4) || undefined;
        if (len > maxFrameBytes) {
          this.refuse(`a ${len}-byte frame is over LIBTRACER_MCP_MAX_FRAME_BYTES (${maxFrameBytes})`);
          void this.close('refused an oversized frame');
          return;
        }
      }
      if (this.pendingBytes < header + len) return;
      this.take(header);
      this.send(this.take(len), ts);
    }
  }

  /** @brief The first @p n pending bytes, without consuming them. */
  private head(n: number): Buffer {
    if (this.pending[0].length < n) this.pending = [Buffer.concat(this.pending)];
    return this.pending[0].subarray(0, n);
  }

  /** @brief Consume the first @p n pending bytes: a view when they lie in one chunk, one copy otherwise. */
  private take(n: number): Buffer {
    const out = this.pending.length > 0 && this.pending[0].length >= n ? this.pending[0].subarray(0, n) : Buffer.concat(this.pending, n);
    for (let left = n; left > 0; ) {
      const c = this.pending[0];
      if (c.length <= left) {
        this.pending.shift();
        left -= c.length;
      } else {
        this.pending[0] = c.subarray(left);
        left = 0;
      }
    }
    this.pendingBytes -= n;
    return out;
  }

  /** @brief In: write one value, under the in-flight bound. */
  private send(payload: Uint8Array, ts: bigint | undefined): void {
    const cap = Math.max(1, this.opts.queue);
    const bytesCap = this.opts.queueBytes ?? Infinity;
    const full = () => this.inFlight >= cap || this.inFlightBytes >= bytesCap;
    if (full() && this.datagram) {
      this.drops++;
      return;
    }
    const value = encodeValue(payload, { longLength: payload.length > 0xff00, timestampNs: ts });
    // The payload view keeps its read buffer alive until the write settles, and the encoded copy too.
    const charge = retained(payload) + value.length;
    this.inFlight++;
    this.inFlightBytes += charge;
    this.opts.client.write(this.opts.path, value, this.opts.deadline()).then(
      () => {
        this.messages++;
        this.bytes += payload.length;
      },
      (err: Error) => {
        if (err instanceof FwdError && err.code === FWD_ERROR.BACKPRESSURE) this.backpressure++;
        else this.refuse(`write: ${err.message}`);
      },
    ).finally(() => {
      this.inFlight--;
      this.inFlightBytes -= charge;
      if (this.paused && !full()) {
        this.paused = false;
        this.pauseSource?.(false);
      }
      if (this.ended && this.inFlight === 0) void this.close('the source ended');
    });
    if (full() && !this.paused) {
      this.paused = true;
      this.pauseSource?.(true);
    }
  }

  private sourceEnded(): void {
    this.ended = true;
    if (this.inFlight === 0) void this.close('the source ended');
  }
}

/** @brief `host:port` or `[v6]:port`, with the port checked. */
function hostPort(rest: string, what: string): { host: string; port: number } {
  const at = rest.lastIndexOf(':');
  const host = rest.slice(0, at).replace(/^\[(.*)\]$/, '$1');
  const port = rest.slice(at + 1);
  if (at <= 0 || !/^[0-9]{1,5}$/.test(port) || Number(port) > 65535) throw new CapError(`${what}: ${JSON.stringify(rest)} is not host:port`);
  return { host, port: Number(port) };
}

/** @brief Resolve once @p server listens, or reject with its error. */
function listening(server: Server, where: { path: string } | { port: number; host: string }): Promise<void> {
  return new Promise((resolve, reject) => {
    server.once('error', reject);
    server.listen(where, () => {
      server.off('error', reject);
      resolve();
    });
  });
}

/** @brief Resolve with @p s once it connects, or reject on error or after {@link CONNECT_DEADLINE_MS}. */
function connected(s: Socket, signal?: AbortSignal): Promise<Socket> {
  return new Promise((resolve, reject) => {
    const give = (why: string) => {
      clearTimeout(timer);
      s.destroy();
      reject(new Error(why));
    };
    const timer = setTimeout(() => give(`no connection within ${CONNECT_DEADLINE_MS} ms`), CONNECT_DEADLINE_MS);
    signal?.addEventListener('abort', () => give('cancelled'), { once: true });
    s.once('error', (err) => {
      clearTimeout(timer);
      reject(err);
    });
    s.once('connect', () => {
      clearTimeout(timer);
      resolve(s);
    });
  });
}

/** @brief An endpoint name in the bridge folder: no separator, no leading dot, at most 80 characters, so `/proc/self/fd/<fd>/<name>` fits a socket address. */
export const ENDPOINT_NAME = /^[A-Za-z0-9_][A-Za-z0-9._-]{0,79}$/;

/**
 * @brief The server's bridge folder, `<workdir>/.bridges`: where every `unix:` and `fifo:`
 * endpoint lives, by name. The server creates it (mode 0700), pins its device and inode, and
 * holds it open (`O_DIRECTORY | O_NOFOLLOW`) from start. Every bind, connect, open, lstat and
 * unlink goes through that descriptor (`/proc/self/fd/<fd>/<name>`), so it lands in the pinned
 * directory even if the path is swapped later (this includes the unlink Node itself does when a
 * listening socket closes); and an open refuses when the path no longer names that directory.
 * The sandbox binds it read-only. Linux only: it needs /proc.
 */
export class BridgeFolder {
  /** @brief Its path, as a peer outside the server names it. */
  readonly path: string;
  private readonly dev: number;
  private readonly ino: number;
  private readonly fd: number;

  /**
   * @brief Create (or adopt) the folder under @p workdir.
   * @throws {RangeError} when it exists and is not a plain directory
   */
  constructor(workdir: string) {
    this.path = join(workdir, BRIDGE_DIR);
    mkdirSync(this.path, { recursive: true, mode: 0o700 });
    const st = lstatSync(this.path);
    if (!st.isDirectory() || st.isSymbolicLink()) throw new RangeError(`${this.path} is not a plain directory`);
    this.fd = openSync(this.path, constants.O_RDONLY | constants.O_DIRECTORY | constants.O_NOFOLLOW);
    // Pin what the descriptor holds, and take a folder this server did not create only if it is ours alone.
    const held = fstatSync(this.fd);
    if (held.uid !== process.getuid?.() || (held.mode & 0o077) !== 0) throw new RangeError(`${this.path} must be owned by this user with mode 0700`);
    this.dev = held.dev;
    this.ino = held.ino;
  }

  /** @brief Whether the folder is still the directory pinned at start. */
  verified(): boolean {
    try {
      const st = lstatSync(this.path);
      return st.isDirectory() && !st.isSymbolicLink() && st.dev === this.dev && st.ino === this.ino;
    } catch {
      return false;
    }
  }

  /**
   * @brief Endpoint @p name, after checking the name and the folder: `at` reaches it through the
   * held descriptor, `shown` is the path a peer outside uses.
   * @throws {CapError} naming the rule
   */
  file(name: string, what: string): { at: string; shown: string } {
    if (!ENDPOINT_NAME.test(name)) throw new CapError(`${what}: ${JSON.stringify(name)} is not an endpoint name; unix: and fifo: endpoints are names in the server's bridge folder`);
    if (!this.verified()) throw new CapError(`${what}: the bridge folder is not the verified directory; refused`);
    return { at: `/proc/self/fd/${this.fd}/${name}`, shown: join(this.path, name) };
  }
}

/** @brief Whether @p path is a file of the kind @p is asks for, and not a symbolic link. */
function isKind(path: string, is: 'socket' | 'fifo'): boolean {
  try {
    const st = lstatSync(path);
    return is === 'socket' ? st.isSocket() : st.isFIFO();
  } catch {
    return false;
  }
}

/**
 * @brief Check @p spec against the policy, then open it and attach it to @p b.
 *
 * `unix:<name>` and `fifo:<name>` are names in the {@link BridgeFolder}; a FIFO must exist
 * there, and an out-bridge's FIFO must already have its reader. `tcp:<host>:<port>` and `udp:<host>:<port>`
 * must be on `allowedEndpoints`, loopback included; a non-loopback host also needs `--allow-remote`. `listen` binds and takes the
 * first peer; `connect` dials, and gives up on @p signal. UDP sends (out) or binds (in).
 * @returns what was bound: a path, or a host and port
 * @throws {CapError} naming the endpoint and the rule
 */
export async function openEndpoint(b: Bridge, spec: string, mode: 'listen' | 'connect', p: StreamPolicy, folder: BridgeFolder | null, signal?: AbortSignal): Promise<Record<string, unknown>> {
  const colon = spec.indexOf(':');
  const kind = colon < 0 ? spec : spec.slice(0, colon);
  const rest = spec.slice(colon + 1);
  const out = b.opts.direction === 'out';
  switch (kind) {
    case 'unix':
    case 'fifo':
      if (folder === null) throw new CapError(`${kind} endpoint: it needs a workdir in the config`);
      break;
  }
  switch (kind) {
    case 'unix': {
      const { at, shown } = (folder as BridgeFolder).file(rest, 'unix endpoint');
      if (mode === 'connect') {
        if (!isKind(at, 'socket')) throw new CapError(`unix endpoint: ${JSON.stringify(rest)} is not a socket in the bridge folder`);
        b.attachStream(await connected(connect(at), signal));
        return { path: shown };
      }
      const server = createServer((s) => b.attachStream(s));
      await listening(server, { path: at });
      // Close and unlink through the same descriptor path, so both land in the pinned folder only.
      b.onClose(() => {
        server.close();
        try {
          if (isKind(at, 'socket')) unlinkSync(at);
        } catch {
          // Gone already: nothing of ours is left to remove.
        }
      });
      return { path: shown };
    }
    case 'fifo': {
      const { at: path } = (folder as BridgeFolder).file(rest, 'fifo endpoint');
      if (!isKind(path, 'fifo')) throw new CapError(`fifo endpoint: ${JSON.stringify(rest)} is not a FIFO in the bridge folder`);
      let fd: number;
      try {
        fd = openSync(path, (out ? constants.O_WRONLY : constants.O_RDONLY) | constants.O_NONBLOCK | constants.O_NOFOLLOW);
      } catch (err) {
        const code = (err as NodeJS.ErrnoException).code;
        throw new CapError(code === 'ENXIO' ? `fifo endpoint: ${JSON.stringify(rest)} has no reader yet; start the reader first` : `fifo endpoint: ${JSON.stringify(rest)} could not be opened`);
      }
      b.attachStream(new Socket({ fd, readable: !out, writable: out }));
      return { path: join((folder as BridgeFolder).path, rest) };
    }
    case 'tcp': {
      const { host, port } = hostPort(rest, 'tcp endpoint');
      checkEndpoint(p, host, 'tcp endpoint', port);
      if (mode === 'connect') {
        b.attachStream(await connected(connect(port, host), signal));
        return { host, port };
      }
      const server = createServer((s) => b.attachStream(s));
      await listening(server, { port, host });
      b.onClose(() => server.close());
      return { host, port: (server.address() as { port: number }).port };
    }
    case 'udp': {
      const { host, port } = hostPort(rest, 'udp endpoint');
      checkEndpoint(p, host, 'udp endpoint', port);
      const sock = createSocket(isIP(host) === 6 ? 'udp6' : 'udp4');
      if (out) {
        b.attachDatagram(sock, { host, port });
        return { host, port };
      }
      await new Promise<void>((resolve, reject) => {
        sock.once('error', reject);
        sock.bind(port, host, () => resolve());
      });
      b.attachDatagram(sock, null);
      return { host, port: sock.address().port };
    }
    default:
      throw new CapError(`endpoint ${JSON.stringify(spec)}: the kinds are unix:<path>, fifo:<path>, tcp:<host>:<port> and udp:<host>:<port>`);
  }
}
