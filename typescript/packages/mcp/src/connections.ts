// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Named connections, each with its own client and its own bounded subscriptions.
 *
 * Connections are independent: each has its own link, client and request queue, so a slow or
 * refused one never blocks another. Closing one, by `connect` under its name again, by the link
 * going down or by the server stopping, clears its subscriptions.
 */

import type { Tlv } from '@avatarsd-llc/libtracer';
import { LibtracerClient } from '@avatarsd-llc/libtracer-client';
import type { ClientTransport, Subscription } from '@avatarsd-llc/libtracer-client';
import type { Caps, DialedLink, ServerConfig } from './config.js';

/** @brief One value a subscription received: its payload and the host's monotonic receive time. */
export interface Received {
  /** @brief The delivered VALUE's payload bytes. */
  readonly value: Uint8Array;
  /** @brief The delivered TLV. */
  readonly tlv: Tlv;
  /** @brief `process.hrtime.bigint()` when the value arrived, in ns. */
  readonly atNs: bigint;
}

/**
 * @brief A fixed-capacity buffer of received values: full, it drops the oldest and counts it.
 */
export class DropOldest {
  private readonly slots: (Received | undefined)[];
  private head = 0;
  private size = 0;
  /** @brief Values dropped since the last {@link DropOldest.take}. */
  dropped = 0;
  /** @brief Values dropped since the subscription opened. */
  droppedTotal = 0;
  /** @brief Values received since the subscription opened. */
  receivedTotal = 0;

  /**
   * @brief An empty buffer.
   * @param capacity how many values it holds; at least 1
   */
  constructor(capacity: number) {
    this.slots = new Array(Math.max(1, capacity));
  }

  /** @brief Append @p item, dropping the oldest value when full. */
  push(item: Received): void {
    this.receivedTotal++;
    const cap = this.slots.length;
    if (this.size === cap) {
      this.head = (this.head + 1) % cap;
      this.size--;
      this.dropped++;
      this.droppedTotal++;
    }
    this.slots[(this.head + this.size) % cap] = item;
    this.size++;
  }

  /** @brief Remove and return every buffered value, oldest first, and reset {@link DropOldest.dropped}. */
  take(): Received[] {
    const cap = this.slots.length;
    const out: Received[] = [];
    for (let i = 0; i < this.size; i++) {
      const at = (this.head + i) % cap;
      out.push(this.slots[at] as Received);
      this.slots[at] = undefined;
    }
    this.head = 0;
    this.size = 0;
    this.dropped = 0;
    return out;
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

/** @brief One named connection: a dialled link, the client over it, and its subscriptions. */
export class Connection {
  /** @brief The name the agent gave it at `connect`. */
  readonly name: string;
  /** @brief The node URL it dialled. */
  readonly url: string;
  /** @brief The client every tool call on this connection goes through. */
  readonly client: LibtracerClient;
  /** @brief Its open subscriptions, by id. */
  readonly subscriptions = new Map<string, OpenSubscription>();
  /** @brief Why it closed, or `null` while open. */
  closed: string | null = null;
  private readonly link: DialedLink;
  private readonly caps: Caps;
  private readonly listeners: CloseListener[] = [];
  private nextId = 1;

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
    this.client = new LibtracerClient(seam, { requestTimeoutMs: config.requestTimeoutMs });
  }

  /**
   * @brief Tell @p listener once when this connection closes. A module that holds state per
   * connection (a stream bridge, say) registers here to release it.
   */
  onClosed(listener: CloseListener): void {
    if (this.closed !== null) listener(this.closed);
    else this.listeners.push(listener);
  }

  /** @brief Whether another subscription fits under the per-connection cap. */
  hasRoomForSubscription(): boolean {
    return this.subscriptions.size < this.caps.maxSubscriptionsPerConnection;
  }

  /** @brief A fresh subscription id on this connection. */
  mintId(): string {
    return `s${this.nextId++}`;
  }

  /** @brief A new buffer of the configured capacity. */
  newBuffer(): DropOldest {
    return new DropOldest(this.caps.subscriptionBuffer);
  }

  /** @brief Close the link and clear everything held for it. */
  async close(cause: string): Promise<void> {
    this.drop(cause);
    await this.link.close().catch(() => undefined);
  }

  /** @brief Mark closed, clear the subscriptions and tell the listeners, once. */
  private drop(cause: string): void {
    if (this.closed !== null) return;
    this.closed = cause;
    this.subscriptions.clear();
    for (const l of this.listeners.splice(0)) l(cause);
  }
}

/** @brief The server's connections, by name, under the connection cap. */
export class ConnectionRegistry {
  private readonly byName = new Map<string, Connection>();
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
   * name is closed first; the cap counts open connections only.
   * @throws {Error} when the dial fails; nothing is registered then
   * @throws {CapError} when the connection cap is reached
   */
  async open(name: string, url: string): Promise<Connection> {
    const old = this.byName.get(name);
    if (old) {
      this.byName.delete(name);
      await old.close('replaced by a new connect');
    }
    if (this.byName.size >= this.config.caps.maxConnections) {
      throw new CapError(`the server holds at most ${this.config.caps.maxConnections} connections (LIBTRACER_MCP_MAX_CONNECTIONS)`);
    }
    const link = await this.config.dial(url);
    const conn = new Connection(name, url, link, this.config);
    this.byName.set(name, conn);
    conn.onClosed(() => {
      if (this.byName.get(name) === conn) this.byName.delete(name);
    });
    return conn;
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

/** @brief A request the server refuses by its own configuration: a cap or the write flag. */
export class CapError extends Error {
  /**
   * @brief A refusal by the server itself.
   * @param message what was refused, and which setting refuses it
   */
  constructor(message: string) {
    super(message);
    this.name = 'CapError';
  }
}
