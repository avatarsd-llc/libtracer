// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Named connections, each with its own client and its own bounded subscriptions.
 *
 * Connections are independent: each has its own link, client and request queue, so a slow or
 * refused one never blocks another. Closing one, by `connect` under its name again, by the link
 * going down or by the server stopping, clears its subscriptions.
 *
 * Requests run concurrently, so every cap is reserved synchronously, before the first `await`
 * of the call that needs it, and released when that call ends: parallel calls can never
 * together exceed a cap.
 */

import type { Tlv } from '@avatarsd-llc/libtracer';
import { LibtracerClient } from '@avatarsd-llc/libtracer-client';
import type { RequestOptions } from '@avatarsd-llc/libtracer-client';
import type { ClientTransport, Subscription } from '@avatarsd-llc/libtracer-client';
import type { Caps, DialedLink, ServerConfig } from './config.js';
import { CapError } from './errors.js';
import { renderTlv } from './render.js';
import type { RenderedTlv } from './render.js';

export { CapError };

/**
 * @brief One value a subscription received, as retained: its bounded rendering, the bytes that
 * rendering costs, and the host's monotonic receive time. The frame itself is not kept.
 */
export interface Received {
  /** @brief The delivered TLV, rendered within the render caps. */
  readonly rendered: RenderedTlv;
  /**
   * @brief What it costs to keep and to return, in bytes: the JSON of the exact element `collect`
   * puts in its `values` list, `{"atNs":…,"value":…}`, plus the comma that separates it.
   */
  readonly bytes: number;
  /** @brief `process.hrtime.bigint()` when the value arrived, in ns. */
  readonly atNs: bigint;
}

/**
 * @brief What a buffer keeps of a delivered @p tlv: its rendering within the caps, charged at the
 * JSON size of the element `collect` returns for it (see {@link collectElement}). Rendering copies
 * what it shows, so the frame and its decoded tree are not retained.
 */
export function retain(tlv: Tlv, atNs: bigint, caps: Caps): Received {
  const rendered = renderTlv(tlv, caps.maxRenderBytes, caps.maxRenderNodes, caps.maxRenderDepth);
  return { rendered, bytes: Buffer.byteLength(JSON.stringify(collectElement(atNs, rendered))) + 1, atNs };
}

/** @brief The element `collect` returns for one received value. */
export function collectElement(atNs: bigint, rendered: RenderedTlv): { atNs: string; value: RenderedTlv } {
  return { atNs: atNs.toString(), value: rendered };
}

/**
 * @brief A buffer of received values bounded by count and by the bytes it retains: past either
 * bound it drops the oldest and counts it. A value larger than the byte bound alone is dropped on
 * arrival.
 */
export class DropOldest {
  private readonly slots: (Received | undefined)[];
  private readonly maxBytes: number;
  private head = 0;
  private size = 0;
  private held = 0;
  private released = false;
  /** @brief Values dropped since the last {@link DropOldest.take}. */
  dropped = 0;
  /** @brief Values dropped since the subscription opened. */
  droppedTotal = 0;
  /** @brief Values received since the subscription opened. */
  receivedTotal = 0;

  /**
   * @brief An empty buffer.
   * @param capacity how many values it holds; at least 1
   * @param maxBytes how many payload bytes it holds
   */
  constructor(capacity: number, maxBytes: number) {
    this.slots = new Array(Math.max(1, capacity));
    this.maxBytes = maxBytes;
  }

  /** @brief Bytes retained now. */
  get bytes(): number {
    return this.held;
  }

  /** @brief Append @p item, dropping the oldest values until both bounds hold. Ignored once released. */
  push(item: Received): void {
    if (this.released) return;
    this.receivedTotal++;
    if (item.bytes > this.maxBytes) {
      this.countDrop();
      return;
    }
    while (this.size === this.slots.length || this.held + item.bytes > this.maxBytes) this.dropHead();
    this.slots[(this.head + this.size) % this.slots.length] = item;
    this.size++;
    this.held += item.bytes;
  }

  /**
   * @brief Remove and return buffered values, oldest first, while their retained bytes stay within
   * @p budget. The oldest is returned even when it alone is over @p budget, so one value can never
   * block the queue; the caller reports it by size. Resets {@link DropOldest.dropped}.
   * @returns the values, and whether more remain buffered
   */
  take(budget = Infinity): { values: Received[]; more: boolean } {
    const values: Received[] = [];
    let spent = 0;
    while (this.size > 0) {
      const next = this.slots[this.head] as Received;
      if (values.length > 0 && spent + next.bytes > budget) break;
      spent += next.bytes;
      values.push(next);
      this.slots[this.head] = undefined;
      this.head = (this.head + 1) % this.slots.length;
      this.size--;
      this.held -= next.bytes;
    }
    this.dropped = 0;
    return { values, more: this.size > 0 };
  }

  /** @brief Free every held value and ignore later arrivals. */
  release(): void {
    this.take();
    this.released = true;
  }

  /** @brief Drop the oldest held value. */
  private dropHead(): void {
    const old = this.slots[this.head] as Received;
    this.slots[this.head] = undefined;
    this.head = (this.head + 1) % this.slots.length;
    this.size--;
    this.held -= old.bytes;
    this.countDrop();
  }

  /** @brief Count one drop. */
  private countDrop(): void {
    this.dropped++;
    this.droppedTotal++;
  }
}

/** @brief One open subscription on a connection. */
export interface OpenSubscription {
  /** @brief Its id, unique on its connection. */
  readonly id: string;
  /** @brief The producer path it was written to. */
  readonly path: string;
  /** @brief The client's handle: the producer's entry and the clear. */
  readonly handle: Subscription;
  /** @brief What it received and has not yet been collected. */
  readonly buffer: DropOldest;
}

/** @brief A listener told once when a connection closes, with the cause. */
export type CloseListener = (cause: string) => void;

/** @brief Give back what a reservation holds. Calling it again does nothing. */
export type Release = () => void;

/** @brief One named connection: a dialled link, the client over it, and its subscriptions. */
export class Connection {
  /** @brief The name the agent gave it at `connect`. */
  readonly name: string;
  /** @brief The node URL it dialled. */
  readonly url: string;
  /** @brief The client every tool call on this connection goes through. */
  readonly client: LibtracerClient;
  /**
   * @brief A fresh deadline for one client call, on this server's clock:
   * `{ signal: AbortSignal.timeout(requestTimeoutMs) }`. Every call through {@link client} passes one.
   */
  readonly deadline: () => RequestOptions;
  /** @brief Its open subscriptions, by id. */
  readonly subscriptions = new Map<string, OpenSubscription>();
  /** @brief Why it closed, or `null` while open. */
  closed: string | null = null;
  private readonly link: DialedLink;
  private readonly caps: Caps;
  private readonly listeners: CloseListener[] = [];
  private nextId = 1;
  private reservedSubscriptions = 0;

  /**
   * @brief Build the client over a dialled link.
   * @param name   the connection's name
   * @param url    the URL it dialled
   * @param link   the dialled link
   * @param config the server configuration
   */
  constructor(name: string, url: string, link: DialedLink, config: ServerConfig) {
    this.name = name;
    this.url = url;
    this.link = link;
    this.caps = config.caps;
    // The client is built over a seam that forwards to the link and also tells this connection
    // when the link closes, so its subscriptions are cleared with it.
    const seam: ClientTransport = {
      send: (frame) => link.send(frame),
      onFrame: (receiver) => link.onFrame(receiver),
      onClose: (handler) =>
        link.onClose?.(
          handler === null
            ? null
            : (cause) => {
                handler(cause);
                this.drop(`link down${cause ? `: ${cause.message}` : ''}`);
              },
        ),
    };
    this.client = new LibtracerClient(seam);
    const ms = config.requestTimeoutMs;
    this.deadline = () => ({ signal: AbortSignal.timeout(ms) });
  }

  /**
   * @brief Tell @p listener once when this connection closes. A module that holds state per
   * connection (a stream bridge, say) registers here to release it.
   */
  onClosed(listener: CloseListener): void {
    if (this.closed !== null) listener(this.closed);
    else this.listeners.push(listener);
  }

  /**
   * @brief Reserve one subscription under the per-connection cap, synchronously. Call it before
   * the first `await`; release it once the subscription is in {@link Connection.subscriptions}
   * (which then counts it) or has failed.
   * @throws {CapError} when the cap is reached, counting reservations in flight
   */
  reserveSubscription(): Release {
    if (this.closed !== null) throw new CapError(`connection ${this.name} closed: ${this.closed}`);
    if (this.subscriptions.size + this.reservedSubscriptions >= this.caps.maxSubscriptionsPerConnection) {
      throw new CapError(`connection ${this.name} holds at most ${this.caps.maxSubscriptionsPerConnection} subscriptions (LIBTRACER_MCP_MAX_SUBSCRIPTIONS)`);
    }
    this.reservedSubscriptions++;
    let held = true;
    return () => {
      if (held) this.reservedSubscriptions--;
      held = false;
    };
  }

  /** @brief A fresh subscription id on this connection. */
  mintId(): string {
    return `s${this.nextId++}`;
  }

  /** @brief What a buffer on this connection keeps of a delivered @p tlv (see {@link retain}). */
  retain(tlv: Tlv, atNs: bigint): Received {
    return retain(tlv, atNs, this.caps);
  }

  /** @brief A new buffer of the configured count and byte bounds. */
  newBuffer(): DropOldest {
    return new DropOldest(this.caps.subscriptionBuffer, this.caps.subscriptionBufferBytes);
  }

  /** @brief Close the link and clear everything held for it. */
  async close(cause: string): Promise<void> {
    this.drop(cause);
    await this.link.close().catch(() => undefined);
  }

  /** @brief Mark closed, free the subscriptions and tell the listeners, once. */
  private drop(cause: string): void {
    if (this.closed !== null) return;
    this.closed = cause;
    for (const sub of this.subscriptions.values()) sub.buffer.release();
    this.subscriptions.clear();
    for (const l of this.listeners.splice(0)) l(cause);
  }
}

/** @brief The server's connections, by name, under the connection cap. */
export class ConnectionRegistry {
  private readonly byName = new Map<string, Connection>();
  private readonly opening = new Set<string>();
  private readonly config: ServerConfig;

  /**
   * @brief An empty registry.
   * @param config the server configuration
   */
  constructor(config: ServerConfig) {
    this.config = config;
  }

  /**
   * @brief Dial @p url and register the connection as @p name. A connection already under that
   * name is closed first. The cap counts open connections and dials in flight, reserved before
   * the dial starts.
   * @throws {Error} when the dial fails; nothing is registered then
   * @throws {CapError} when the connection cap is reached, or a dial under @p name is in flight
   */
  async open(name: string, url: string): Promise<Connection> {
    if (this.opening.has(name)) throw new CapError(`a connect under ${JSON.stringify(name)} is already in progress`);
    const old = this.byName.get(name);
    const open = this.byName.size - (old ? 1 : 0) + this.opening.size;
    if (open >= this.config.caps.maxConnections) {
      throw new CapError(`the server holds at most ${this.config.caps.maxConnections} connections (LIBTRACER_MCP_MAX_CONNECTIONS)`);
    }
    this.opening.add(name);
    try {
      if (old) {
        this.byName.delete(name);
        await old.close('replaced by a new connect');
      }
      const link = await this.config.dial(url, this.config.caps);
      const conn = new Connection(name, url, link, this.config);
      this.byName.set(name, conn);
      conn.onClosed(() => {
        if (this.byName.get(name) === conn) this.byName.delete(name);
      });
      return conn;
    } finally {
      this.opening.delete(name);
    }
  }

  /** @brief The open connection named @p name, or `undefined`. */
  get(name: string): Connection | undefined {
    return this.byName.get(name);
  }

  /** @brief Every open connection. */
  list(): Connection[] {
    return [...this.byName.values()];
  }

  /** @brief Close every connection. */
  async closeAll(cause: string): Promise<void> {
    const all = [...this.byName.values()];
    this.byName.clear();
    await Promise.all(all.map((c) => c.close(cause)));
  }
}
