// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief LibtracerClient — the experimental browser/Node client SDK (#56,
 * ADR-0034).
 *
 * It composes the cross-validated codec (@avatarsd-llc/libtracer) over an
 * INJECTED transport seam (`@avatarsd-llc/libtracer-ws`'s TransportWs satisfies
 * it structurally), so it is browser/Node-agnostic and testable against an
 * in-memory fake with no live socket.
 *
 * The client speaks the path-addressed operations over `FWD` (RFC-0004, RFC-0030 §8):
 *   - read(path)            — FWD{ op=READ,  dst=path, src=<reply-ep>/~o<token> }
 *   - write(path, valueTLV) — FWD{ op=WRITE, dst=path, src=…, payload }
 *   - readField(path, sel)  — FWD{ op=READ,  dst=path, FIELD=sel, src=… }
 *   - subscribe(prod, h)    — FWD{ op=WRITE, dst=prod, FIELD=:subscribers[],
 *                                  src=<reply-ep>/sub<n>/~o<token>, payload=SUBSCRIBER{} }
 *     and its unsubscribe()  — FWD{ op=WRITE, dst=prod, FIELD=:subscribers[N] + generation,
 *                                  src=…, payload=STATUS{} }
 * Each one sends a request and resolves the reply write the responder sends back to its `src`:
 * `FWD{ op=WRITE, dst=<that src>, src=<empty>, 0x15?, <outcome> }`. A top-level `ERROR` outcome
 * rejects with a typed {@link FwdError}; anything else is the result. See
 * {@link LibtracerClient} §matching for how a reply finds its request.
 *
 * The client holds no timer and reads no clock. A request ends when its reply matches, when the
 * transport closes, or when the caller's `AbortSignal` aborts: the signal is the application's
 * clock (RFC-0030 §10.3). Pass `AbortSignal.timeout(ms)` for a deadline.
 */

import { TYPE, decode, CodecError } from '@avatarsd-llc/libtracer';
import type { Tlv } from '@avatarsd-llc/libtracer';
import { encodeValue, encodePath, encodeSubscriber, pathSegments, pathTlv, learnedChain } from './tlv.js';
import type { ValueOptions, SubscriberOptions } from './tlv.js';
import {
  FWD_OP,
  FWD_OPCODE_MASK,
  FWD_ERROR,
  encodeFwd,
  parseFwdTlv,
  replyTokenOf,
  replyErrorCode,
  replyErrorPath,
  fwdErrorName,
  fwdErrorPath,
  fwdErrorCodeForPath,
  decodeSubscriberEntry,
  entryLevel,
  parseField,
} from './fwd.js';
import type { ParsedFwd, FieldLevel, SubscriberEntry } from './fwd.js';

/**
 * @brief The minimal connection seam the client drives.
 *
 * `TransportWs` from `@avatarsd-llc/libtracer-ws` satisfies this structurally
 * (so the client never imports it — keeping the transport an optional peer).
 *
 * One transport is one link to one peer: every frame its receiver is handed came from that
 * peer. That is what lets the client accept a reply only from the link and the peer its request
 * used (RFC-0030 §9.2 condition 2) with no per-frame identity: a transport that relays frames
 * from several peers through one receiver gives the client the link check alone.
 */
export interface ClientTransport {
  /** @brief Put one complete libtracer TLV frame on the wire. */
  send(frame: Uint8Array): void;
  /** @brief Register (or clear with `null`) the inbound-frame receiver. */
  onFrame(receiver: ((bytes: Uint8Array) => void) | null): void;
  /**
   * @brief Register (or clear with `null`) the connection-closed notifier — invoked once
   * when the underlying connection closes or errors out, with the cause when one
   * is known. OPTIONAL: a transport without it never notifies the client of a
   * close, so a pending request then ends only by its caller's `AbortSignal`.
   */
  onClose?(handler: ((cause?: Error) => void) | null): void;
}

/** @brief A delivered VALUE: its opaque payload bytes plus the decoded TLV it came from. */
export type ValueHandler = (value: Uint8Array, tlv: Tlv) => void;

/** @brief Per-request options: how the caller ends a request it no longer waits for. */
export interface RequestOptions {
  /**
   * @brief Aborting it ends the request: the call rejects with the signal's `reason`, and a reply
   * that arrives later matches nothing and is dropped. The client has no deadline of its own;
   * pass `AbortSignal.timeout(ms)` for one. Absent, the request waits for its reply or for the
   * transport to close.
   */
  readonly signal?: AbortSignal;
}

/**
 * @brief End a {@link LibtracerClient.subscribe} subscription: clear the producer's entry, then
 * detach the handler (see its docs).
 */
export type Unsubscribe = (opts?: RequestOptions) => Promise<void>;

/** @brief What {@link LibtracerClient.subscribe} resolves to once the producer accepted it. */
export interface Subscription {
  /**
   * @brief The producer's entry for this subscription (RFC-0030 §9.7): its slot and generation.
   * A `:subscribers[N]` write through {@link entryLevel} reaches this entry only.
   */
  readonly entry: SubscriberEntry;
  /** @brief Clear the producer's entry, then detach the handler. */
  readonly unsubscribe: Unsubscribe;
}

/** @brief Options for {@link LibtracerClient}. */
export interface ClientOptions {
  /**
   * @brief The originator's reply endpoint, as path segments. Every request's `src` is this
   * endpoint followed by the request's own reply token; a subscription's is one segment below it
   * (`<reply-ep>/sub<n>/~o<token>`), and its deliveries come to `<reply-ep>/sub<n>`. Over a
   * single ws hop the responder replies back over the same link, so any 1+-segment path is fine;
   * default `["client"]`.
   */
  readonly replyEndpoint?: string[];
}

/**
 * @brief A reply write whose outcome is a top-level `ERROR`, surfaced as a typed rejection.
 *
 * `.code` is the registered u16 wire ERROR code (see {@link FWD_ERROR});
 * `.codeName` its symbolic name.
 */
export class FwdError extends Error {
  /** @brief The registered u16 wire ERROR code (a {@link FWD_ERROR} value). */
  readonly code: number;
  /** @brief The symbolic ERROR name (e.g. `"NOT_FOUND"`, `"TYPE_MISMATCH"`). */
  readonly codeName: string;
  /**
   * @brief The canonical `tr::<concept>::<error>` namespace path (RFC-0002 §A) — from
   * the frozen registry for a registered code, or carried verbatim by a
   * string-form (NAME identity) ERROR reply. `null` when neither is known.
   */
  readonly path: string | null;
  /**
   * @brief True when this client ended the request itself and no reply carried the error: the
   * `TRANSPORT_DOWN` of its own transport closing (RFC-0030 §9.4). False for a node's answer.
   */
  readonly local: boolean;
  /**
   * @brief Build the typed rejection from either wire identity form.
   * @param code the registered u16 code carried in the reply's `ERROR{ VALUE u16 }` per
   *   RFC-0002 (0 when absent)
   * @param path the string-form `tr::…` identity when the reply carried an
   *   `ERROR{ NAME utf8-path }` instead of a registered code
   * @param local what ended the request on this side, when no reply carried the error (the
   *   transport closing); it replaces "reply" in the message
   */
  constructor(code: number, path?: string | null, local?: string) {
    // A string-form identity that names a registered error resolves back to its
    // code, so both wire forms surface identically (never UNKNOWN).
    const resolved = code === 0 && path ? fwdErrorCodeForPath(path) : code;
    const trPath = path ?? fwdErrorPath(resolved);
    const name = resolved === 0 && trPath ? trPath : fwdErrorName(resolved);
    const hex = `0x${resolved.toString(16).padStart(4, '0')}`;
    super(local === undefined ? `FWD reply ERROR ${name} (${hex})` : `FWD ERROR ${name} (${hex}): ${local}`);
    this.name = 'FwdError';
    this.code = resolved;
    this.codeName = name;
    this.path = trPath;
    this.local = local !== undefined;
  }
}

/**
 * @brief The outcome shape a request is answered with (RFC-0030 §8.6, §9.2 condition 3): a READ
 * takes any one TLV, a WRITE the empty `STATUS`, a `:subscribers` write that or the 8-byte entry
 * identity. A top-level `ERROR` answers any of them.
 */
type Shape = 'read' | 'write' | 'entry';

/** @brief A request waiting for its reply write, keyed in `pending` by its token. */
interface Pending {
  /** @brief The outcome shape its op is answered with. */
  readonly shape: Shape;
  /** @brief The reply path it seeded, token last: a reply's `dst` is a tail of it. */
  readonly replyPath: string[];
  /** @brief End it with the reply (it leaves `pending` first). */
  resolve(reply: ParsedFwd): void;
  /** @brief End it with a failure (it leaves `pending` first). */
  reject(err: Error): void;
}

/** @brief The empty `STATUS` TLV, the slot-clear sentinel (vector `framing/empty-status-ok`). */
const EMPTY_STATUS = Uint8Array.of(TYPE.STATUS, 0x00, 0x00, 0x00);

/** @brief A per-client epoch: 32 bits from the platform's Web Crypto random source (Node >= 20, every browser). */
function clientEpoch(): number {
  const words = new Uint32Array(1);
  (globalThis as unknown as { crypto: { getRandomValues(a: Uint32Array): Uint32Array } }).crypto.getRandomValues(words);
  return words[0];
}

/**
 * @brief Is `fwd`, which did not parse, shaped as a reply write: op `WRITE` and a `dst` `PATH`
 * ending in a reply token?
 */
function isMalformedReplyWrite(fwd: Tlv): boolean {
  const [op, dst] = fwd.children;
  return op?.type === TYPE.VALUE && ((op.payload[0] ?? 0) & FWD_OPCODE_MASK) === FWD_OP.WRITE &&
    dst?.type === TYPE.PATH && replyTokenOf(dst) !== null;
}

/** @brief Does `payload` answer a request of `shape` (RFC-0030 §8.6, §9.2 condition 3)? */
function fitsShape(payload: Tlv, shape: Shape): boolean {
  if (payload.type === TYPE.ERROR) {
    // The identity is its first child (RFC-0002 §C): a u16 code, or the string-form path.
    const id = payload.children[0];
    return (id?.type === TYPE.VALUE && id.payload.length === 2) || id?.type === TYPE.NAME;
  }
  if (shape === 'read') return true;
  const ack = payload.type === TYPE.STATUS && payload.payload.length === 0 && payload.children.length === 0;
  return ack || (shape === 'entry' && payload.type === TYPE.VALUE && payload.payload.length === 8);
}

/**
 * @brief A WebSocket/transport-agnostic libtracer client over the RFC-0004
 * `FWD` plane.
 *
 * Construct over any {@link ClientTransport}; issue {@link read} / {@link write} /
 * {@link readField} / {@link writeField} (resolving the responder's reply write), or
 * {@link subscribe} to register a SUBSCRIBER and receive its deliveries. Inbound
 * decode errors are routed to {@link onError}, never thrown across the transport's
 * receive callback.
 *
 * @section matching How a reply finds its request (RFC-0030 §9)
 *
 * Every request seeds its `src` with a reply path of its own: the reply endpoint followed by one
 * reply token, `~o` then 8 hex digits of this client's epoch and 12 of a count that never
 * repeats. The epoch is drawn once per client, so a reply to another client's request (another
 * link's) names no token here. The responder's reply write is addressed to that `src`, so it
 * arrives with the token last in its `dst`. A write whose `dst` ends in a token is a reply write
 * and is never delivered as a value. It resolves its request only when all of these hold:
 *
 * 1. the token names a request still pending here, and the `dst` is a tail of the reply path
 *    that request seeded;
 * 2. it arrived on this client's transport, the one link and peer the request left by, while
 *    the connection the request left on is up: a close ends every pending request with a
 *    `TRANSPORT_DOWN` {@link FwdError};
 * 3. its outcome has the request's shape: a top-level `ERROR`, or for a read any one TLV, for a
 *    write the empty `STATUS`, for a `:subscribers` write that or the 8-byte entry identity;
 * 4. its `src` is empty and it carries no `FIELD`.
 *
 * Anything else is dropped, changes nothing and teaches nothing, and is counted in
 * {@link replyUnmatched}: a token this client never issued, a duplicate, a reply after its
 * request was aborted or its transport closed, or one of the wrong shape. Replies carry no order
 * and need none; any number of requests may be outstanding at once, to any mix of vertices.
 * Matching is correlation, not authentication: who may answer is the transport's and the
 * node's ACL's to decide.
 */
export class LibtracerClient {
  private readonly transport: ClientTransport;
  private readonly replyEndpoint: string[];
  /** @brief This client's epoch, the token's first 8 hex digits. */
  private readonly epoch = clientEpoch().toString(16).padStart(8, '0');
  /** @brief The count the next token carries; never reused. */
  private nextToken = 0;
  /**
   * @brief Each live subscription's handler, keyed by its target's last segment
   * (`sub<n>`, the one segment below the reply endpoint).
   */
  private readonly subscriptions = new Map<string, ValueHandler>();
  /** @brief The number the next subscription's target segment carries. */
  private nextSubscription = 1;
  /** @brief The requests waiting for a reply, by token. */
  private readonly pending = new Map<string, Pending>();
  /**
   * @brief The chain each written path's last canonical acknowledgement taught (RFC-0030 §8.7),
   * keyed by the path's segments as JSON: the packed `dst` body {@link write} sends instead of
   * the canonical path. One entry per distinct path this client has written, each shorter than
   * that path's canonical body, dropped on `NOT_FOUND`.
   */
  private readonly chains = new Map<string, Uint8Array>();
  private unmatched = 0;
  private errorHandler: ((err: Error) => void) | null = null;
  private closed: FwdError | null = null;

  /**
   * @brief Bind to the injected transport and start receiving frames.
   * @param transport the injected connection seam (e.g. a connected `TransportWs`).
   * @param options   optional reply-endpoint override.
   */
  constructor(transport: ClientTransport, options: ClientOptions = {}) {
    this.transport = transport;
    this.replyEndpoint = [...(options.replyEndpoint ?? ['client'])];
    pathTlv(this.replyEndpoint); // refuse an endpoint no request could carry, here and not per request
    transport.onFrame((bytes) => this.dispatch(bytes));
    transport.onClose?.((cause) => this.handleClose(cause));
  }

  /**
   * @brief How many reply writes this client dropped because they matched no pending request
   * (RFC-0030 §9.3): an unknown or ended token, a wrong shape, a non-empty `src`.
   */
  get replyUnmatched(): number {
    return this.unmatched;
  }

  /**
   * @brief End every pending request when the transport closes, with `TRANSPORT_DOWN` (RFC-0030
   * §9.4, link down); fail fast the same way afterwards.
   */
  private handleClose(cause?: Error): void {
    const why = 'transport closed' + (cause ? `: ${cause.message}` : '');
    this.closed = new FwdError(FWD_ERROR.TRANSPORT_DOWN, null, why);
    for (const p of [...this.pending.values()]) p.reject(this.closed);
  }

  /* ---------------------------------------------------------- inbound --- */

  /** @brief Register the sink for inbound decode failures and other client-side errors. */
  onError(handler: (err: Error) => void): void {
    this.errorHandler = handler;
  }

  /**
   * @brief Decode one inbound frame: match a reply write, or deliver a write.
   *
   * Only a `FWD{WRITE}` is read. One whose `dst` ends in a reply token is a reply write
   * ({@link LibtracerClient} §matching); any other carrying a `VALUE` is a delivery
   * (delivery-is-a-write, RFC-0004 §D). Every other frame is dropped: a `READ` (the client
   * serves nothing), a retired `AWAIT` or `REPLY` opcode, a non-`FWD` frame.
   */
  private dispatch(bytes: Uint8Array): void {
    let tlv: Tlv;
    let parsed: ParsedFwd;
    try {
      tlv = decode(bytes);
    } catch (err) {
      this.emitError(err instanceof Error ? err : new CodecError(String(err)));
      return;
    }
    if (tlv.type !== TYPE.FWD) return;
    try {
      parsed = parseFwdTlv(tlv);
    } catch (err) {
      // A reply write that does not parse (a second payload, a second 0x15 child) is a reply
      // that matches nothing: counted, never surfaced, so a peer cannot flood the error sink
      // with them (RFC-0030 §9.3). Any other FWD that does not parse is the caller's to see.
      if (isMalformedReplyWrite(tlv)) this.unmatched++;
      else this.emitError(err instanceof Error ? err : new Error(String(err)));
      return;
    }
    if (parsed.op !== FWD_OP.WRITE) return;
    const token = replyTokenOf(parsed.dst);
    if (token !== null) {
      const p = this.pending.get(token);
      if (p !== undefined && this.matches(parsed, p)) p.resolve(parsed);
      else this.unmatched++;
      return;
    }
    if (parsed.payload?.type === TYPE.VALUE) this.deliver(parsed.payload, parsed.dst);
  }

  /** @brief Does `reply`, whose token names `p`, satisfy RFC-0030 §9.2 conditions 1, 3 and 4? */
  private matches(reply: ParsedFwd, p: Pending): boolean {
    const dst = segmentsOf(reply.dst);
    return (
      dst !== null &&
      endsWith(p.replyPath, dst) &&
      reply.src.payload.length === 0 &&
      reply.field === null &&
      reply.payload !== null &&
      fitsShape(reply.payload, p.shape)
    );
  }

  /**
   * @brief Hand a delivered VALUE to the one subscription its `dst` names.
   *
   * A producer addresses a delivery to the target its subscribe request composed: that
   * subscription's `src` without its reply token, `<reply-ep>/sub<n>` (RFC-0021 Amendment 4).
   * `dst` shrinks per hop, so what arrives is a TAIL of that path: its last segment names the
   * subscription and whatever precedes it must end the reply endpoint (a node whose link shares
   * the endpoint's first segment consumes that segment as a hop). A delivery whose `dst` names no
   * live subscription (the bare reply endpoint, a detached or unknown subscription, an escaped
   * path) is dropped.
   *
   * @param value the delivered VALUE TLV
   * @param dst   the delivery's `dst` route
   */
  private deliver(value: Tlv, dst: Tlv): void {
    const segs = segmentsOf(dst);
    if (segs === null || segs.length === 0 || !endsWith(this.replyEndpoint, segs.slice(0, -1))) return;
    this.subscriptions.get(segs[segs.length - 1])?.(value.payload, value);
  }

  private emitError(err: Error): void {
    if (this.errorHandler) this.errorHandler(err);
  }

  /**
   * @brief Send one request and resolve the reply write that matches it.
   *
   * @param build  builds the request frame around the `src` it is given: `at` followed by
   *               this request's own reply token
   * @param shape  the outcome shape the request is answered with
   * @param signal the caller's abort signal, its clock
   * @param at     the path the token follows, the reply endpoint unless a subscription's target
   */
  private request(
    build: (src: string[]) => Uint8Array,
    shape: Shape,
    signal: AbortSignal | undefined,
    at: string[] = this.replyEndpoint,
  ): Promise<ParsedFwd> {
    return new Promise<ParsedFwd>((resolve, reject) => {
      if (this.closed) return reject(this.closed);
      if (signal?.aborted) return reject(abortReason(signal));
      const token = `~o${this.epoch}${(this.nextToken++).toString(16).padStart(12, '0')}`;
      const replyPath = [...at, token];
      const frame = build(replyPath);
      const onAbort = () => entry.reject(abortReason(signal!));
      const end = () => {
        this.pending.delete(token);
        signal?.removeEventListener('abort', onAbort);
      };
      const entry: Pending = {
        shape,
        replyPath,
        resolve: (reply) => (end(), resolve(reply)),
        reject: (err) => (end(), reject(err)),
      };
      this.pending.set(token, entry);
      signal?.addEventListener('abort', onAbort, { once: true });
      try {
        this.transport.send(frame);
      } catch (err) {
        entry.reject(err instanceof Error ? err : new Error(String(err)));
      }
    });
  }

  /** @brief A matched reply's outcome: its payload, or a thrown {@link FwdError} for an `ERROR`. */
  private result(reply: ParsedFwd): Tlv {
    const payload = reply.payload!; // a matched reply has one
    if (payload.type === TYPE.ERROR) {
      // Registered-code and string-form (NAME tr::… path) identities both
      // surface typed — a known path resolves back to its code, never UNKNOWN.
      throw new FwdError(replyErrorCode(reply), replyErrorPath(reply));
    }
    return payload;
  }

  /* --------------------------------------------------------- one-shot --- */

  /**
   * @brief Read a remote vertex's value: `FWD{ op=READ, dst=path, src=<reply-ep>/~o<token> }`.
   *
   * @param path the destination path (a `/`-string like `"/sensor/temp"`, or segments)
   * @param opts the caller's abort signal
   * @returns the value TLV the reply carried
   * @throws {FwdError} when the reply carries an `ERROR` (e.g. NOT_FOUND)
   */
  async read(path: string | string[], opts: RequestOptions = {}): Promise<Tlv> {
    const dst = splitPath(path);
    return this.result(await this.request((src) => encodeFwd({ op: FWD_OP.READ, dst, src }), 'read', opts.signal));
  }

  /**
   * @brief Read a remote vertex's `:field`: `FWD{ op=READ, dst=path,
   * FIELD=selector, src=… }`.
   *
   * A whole-array field (e.g. `:subscribers[]`) resolves to a POINT of the slot TLVs.
   *
   * @param path     the destination path (string or segments)
   * @param selector the `:field` string (e.g. `":subscribers[]"`) or pre-parsed levels
   * @param opts     the caller's abort signal
   * @returns the TLV the reply carried (a slot TLV, or a POINT for a whole array)
   * @throws {FwdError} when the reply carries an `ERROR`
   */
  async readField(path: string | string[], selector: string | FieldLevel[], opts: RequestOptions = {}): Promise<Tlv> {
    const dst = splitPath(path);
    const reply = await this.request(
      (src) => encodeFwd({ op: FWD_OP.READ, dst, field: selector, src }),
      'read',
      opts.signal,
    );
    return this.result(reply);
  }

  /**
   * @brief Write a value to a remote vertex: `FWD{ op=WRITE, dst=path, src=…, payload }`.
   *
   * The compact element (RFC-0029 §6.2, §6.3, RFC-0030 §8.7): an acknowledgement's `0x15` child
   * carries the route as one element per node, the target's `(index, generation)` PAIR among
   * them. A canonical write teaches the client that chain for the path, and later writes spell
   * their `dst` with it: 11 bytes for a node that issued a PAIR instead of its canonical
   * segments, and no name lookup there. When the node answers `NOT_FOUND` to a chain-spelled
   * write (the vertex was retired, or the node restarted), the client drops the chain and sends
   * the same write once more by the canonical path, whose acknowledgement teaches the chain
   * again. One failed request is the whole cost; nothing else is sent and nothing expires.
   *
   * @param path     the destination path (string or segments)
   * @param valueTLV a complete VALUE TLV's bytes (e.g. from {@link encodeValue})
   * @param opts     the caller's abort signal, shared by the fallback write
   * @returns once the responder acknowledges with the empty `STATUS`
   * @throws {FwdError} when the reply carries an `ERROR`
   */
  async write(path: string | string[], valueTLV: Uint8Array, opts: RequestOptions = {}): Promise<void> {
    const dst = splitPath(path);
    // The segments themselves, not a `/`-join: `['a/b']` must not find the chain `/a/b` taught.
    const key = JSON.stringify(dst);
    const chain = this.chains.get(key);
    const send = (spelled: string[] | Uint8Array): Promise<ParsedFwd> =>
      this.request((src) => encodeFwd({ op: FWD_OP.WRITE, dst: spelled, src, payload: valueTLV }), 'write', opts.signal);
    let reply = chain === undefined ? undefined : await send(chain);
    if (reply !== undefined && replyErrorCode(reply) === FWD_ERROR.NOT_FOUND) {
      // A concurrent write may already have learned a fresher chain; keep that one.
      if (this.chains.get(key) === chain) this.chains.delete(key);
      reply = undefined;
    }
    const canonical = reply === undefined;
    reply ??= await send(dst);
    this.result(reply); // throws on ERROR; the ack is the empty STATUS
    const learned = canonical ? learnedChain(reply.reverse, pathTlv(dst).payload.length) : null;
    if (learned !== null) this.chains.set(key, learned);
  }

  /**
   * @brief Write into a remote vertex's FIELD: `FWD{ op=WRITE, dst=path, field=selector,
   * src=…, payload }` — the write counterpart of {@link readField}.
   *
   * The append form (`":children[]"` — a whole-array ELEMENT selector with no index) is
   * how a vertex is CREATED in band: `writeField('/cfg', ':children[]', spec)` mints a
   * `stored_value` child on a remote device (ADR-0017), and
   * `writeField('/sensor/temp', ':subscribers[]', encodeSubscriber(target))` wires the
   * producer to `target`, a place on that producer: one of its own vertices, or a path through
   * one of its links (ADR-0026, RFC-0021 Amendment 2).
   *
   * A CONNECTION is the one thing this door no longer creates. RFC-0014 S7 retired
   * `writeField('/net', ':children[]', …)`: a transport link is now brought up by a
   * WHOLE-VERTEX write to its module's creator endpoint —
   * `write(['net', '<module>', 'conn'], encodeConnSpec(…))`. Removal is the same endpoint
   * written with a bare `NAME{<name>}` payload instead of a SPEC (RFC-0014 §2,
   * reference/13 §2). The module segment is what fixes the transport and the role, which is
   * why the payload carries neither. Generic `:children[]` creation is unaffected.
   *
   * Vector-pinned by `fwd-write-subscriber-field`.
   *
   * A `:subscribers` append or replace that installed an edge answers its entry's identity
   * (RFC-0030 §9.7), which {@link decodeSubscriberEntry} reads; every other write answers the
   * empty `STATUS`, returned as `null`.
   *
   * @param path     the destination path (string or segments)
   * @param selector the field selector (e.g. `":children[]"`, or parsed {@link FieldLevel}s)
   * @param valueTLV a complete payload TLV's bytes (e.g. from {@link encodeConnSpec})
   * @param opts     the caller's abort signal
   * @returns the entry identity `VALUE`, or `null` for the empty `STATUS`
   * @throws {FwdError} when the reply carries an `ERROR`
   */
  async writeField(
    path: string | string[],
    selector: string | FieldLevel[],
    valueTLV: Uint8Array,
    opts: RequestOptions = {},
  ): Promise<Tlv | null> {
    const dst = splitPath(path);
    const levels = typeof selector === 'string' ? parseField(selector) : selector;
    const reply = await this.request(
      (src) => encodeFwd({ op: FWD_OP.WRITE, dst, field: levels, src, payload: valueTLV }),
      levels[0]?.name === 'subscribers' ? 'entry' : 'write',
      opts.signal,
    );
    const out = this.result(reply); // throws on ERROR
    return out.type === TYPE.STATUS ? null : out;
  }

  /**
   * @brief Subscribe to a remote producer: a `WRITE` of a `SUBSCRIBER` that names no target
   * into `producer:subscribers[]` (RFC-0004 §C/§D — subscribe is a field-write).
   *
   * A record with no `PATH` means the writer (RFC-0021 Amendment 2, rule 2): the producer
   * composes the target from the write's return address, its own name for the arrival link
   * followed by the `src` without its last segment, the reply token (Amendment 4). Each call
   * sends its write from a `src` of its own, `<reply-ep>/sub<n>/~o<token>`, so every
   * subscription of this client is another target, `<reply-ep>/sub<n>`, also when two of them
   * name one producer: the producer keeps one entry per target (Amendment 3, rule 7) and folds
   * neither into the other. The acknowledgement comes to the full `src` and matches by its
   * token; `handler` fires only for deliveries whose `dst` is the target.
   *
   * To wire a producer to something else, a vertex on it or a device behind one of its
   * links, use {@link writeField} with `encodeSubscriber(target)`.
   *
   * `unsubscribe()` clears the producer's entry: it writes the empty `STATUS` to
   * `:subscribers[N]` carrying the entry's generation ({@link entryLevel}), over the same
   * transport, and detaches `handler` once the producer replies. The clear reaches this entry
   * only: once the entry is gone or its slot holds another, the producer answers NOT_FOUND,
   * clears nothing, and `unsubscribe()` rejects with that {@link FwdError} (RFC-0030 §9.7).
   * Every other refusal (PERMISSION_DENIED, say) also detaches `handler` and rejects: the entry
   * may still be live then, but the producer has answered, and detaching is the only way left
   * to stop the handler firing. With no reply (an aborted signal, or the `TRANSPORT_DOWN` of a
   * closed transport) it rejects and `handler` stays attached: the clear may not have reached
   * the producer, so the caller can retry it.
   *
   * @param producerPath the producer vertex path (string or segments)
   * @param handler      invoked with each inbound VALUE delivery
   * @param opts         the caller's abort signal, and the SUBSCRIBER's optional children —
   *                     notably RFC-0022 §3.A's `deliveryPolicy`, whose bit 5 asks the producer
   *                     to deliver its latched last value on join (omitted ⇒ today's
   *                     behaviour). Its bit 10, `DELIVERY_PERMANENT`, needs a peer whose name
   *                     outlasts the connection: a producer refuses it for a client that dialled
   *                     a listener, a browser included, and `subscribe` rejects with codeName
   *                     `INVALID_PATH`
   * @returns the producer's entry for it (its slot and generation, RFC-0030 §9.7) and the
   *   `unsubscribe` that clears it
   * @throws {FwdError} when the subscribe-write is rejected
   * @throws {RangeError} when the producer's acknowledgement carries no entry identity. The
   *   handler is detached then, but the producer may still hold an entry for the subscribe;
   *   with no identity there is no generation to clear it by.
   */
  async subscribe(
    producerPath: string | string[],
    handler: ValueHandler,
    opts: SubscriberOptions & RequestOptions = {},
  ): Promise<Subscription> {
    // A copy: the clear `unsubscribe` sends later must not follow a caller's edits to their array.
    const dst = [...splitPath(producerPath)];
    const key = `sub${this.nextSubscription++}`;
    const subscriber = encodeSubscriber(null, opts); // no target: the writer itself
    // Register the handler BEFORE awaiting the ack: a producer may stream its first delivery
    // before its acknowledgement is seen on the wire, and we must not drop it. On a rejected
    // subscribe we detach again.
    this.subscriptions.set(key, handler);
    let entry: SubscriberEntry;
    try {
      const reply = await this.request(
        (src) => encodeFwd({ op: FWD_OP.WRITE, dst, field: ':subscribers[]', src, payload: subscriber }),
        'entry',
        opts.signal,
        [...this.replyEndpoint, key],
      );
      entry = decodeSubscriberEntry(this.result(reply)); // throws on ERROR
    } catch (err) {
      this.subscriptions.delete(key);
      throw err;
    }
    return {
      entry,
      unsubscribe: async (o: RequestOptions = {}) => {
        const reply = await this.request(
          (src) => encodeFwd({ op: FWD_OP.WRITE, dst, field: [entryLevel(entry)], src, payload: EMPTY_STATUS }),
          'entry',
          o.signal,
        );
        this.subscriptions.delete(key);
        this.result(reply); // throws on ERROR: NOT_FOUND when the entry was already gone
      },
    };
  }

  /* ------------------------------------------- pure builders (static) --- */

  /** @brief {@link encodeValue} — the exact VALUE TLV bytes, independently of any transport. */
  static encodeValue(value: Uint8Array, opts?: ValueOptions): Uint8Array {
    return encodeValue(value, opts);
  }

  /** @brief {@link encodePath} — the exact PATH TLV bytes. */
  static encodePath(segments: string[]): Uint8Array {
    return encodePath(segments);
  }

  /** @brief {@link encodeSubscriber} — the exact SUBSCRIBER TLV bytes. */
  static encodeSubscriber(targetPath: string[] | null, opts?: SubscriberOptions): Uint8Array {
    return encodeSubscriber(targetPath, opts);
  }
}

/**
 * @brief Does @p path end with the segments @p tail — the test that a reply's or a delivery's
 * `dst` still names the path this client seeded.
 *
 * A suffix rather than an equality because `dst` shrinks per hop (RFC-0004 §B): a node whose
 * link shares the path's first segment consumes that segment as a hop.
 */
function endsWith(path: string[], tail: string[]): boolean {
  if (tail.length > path.length) return false;
  const at = path.length - tail.length;
  for (let i = 0; i < tail.length; i++) if (path[at + i] !== tail[i]) return false;
  return true;
}

/**
 * @brief A route's segments, or `null` when it names none this client can read: no route, a
 * retired `PATH_REF`, or a `PATH` carrying an escape record such as a PAIR (RFC-0029 §4).
 */
function segmentsOf(route: Tlv | null): string[] | null {
  if (route === null) return null;
  try {
    return pathSegments(route);
  } catch {
    return null;
  }
}

/** @brief The reason an aborted `signal` ends a request with. */
function abortReason(signal: AbortSignal): Error {
  const r: unknown = signal.reason;
  return r instanceof Error ? r : new Error(r === undefined ? 'request aborted' : String(r));
}

/** @brief Normalize a `/`-path string (or segment array) into validated segments. */
function splitPath(path: string | string[]): string[] {
  if (Array.isArray(path)) return path;
  const segs = path.split('/').filter((s) => s.length > 0);
  if (segs.length === 0) throw new RangeError(`path ${JSON.stringify(path)} has no segments`);
  return segs;
}
