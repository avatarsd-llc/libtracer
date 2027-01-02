// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief FWD (0x0F) / FIELD (0x10) builders + decoder for the libtracer client
 * SDK (#56, RFC-0004, ADR-0034/0035).
 *
 * RFC-0004 §3 pins the remote-operation envelope: a self-describing FWD frame carries a
 * `read` or a `write` to a path-as-route. The answer is no opcode of its own: it is a reply
 * write, an ordinary `WRITE` to the request's `src`, the requester's reply path (RFC-0030 §8).
 * These builders produce the EXACT bytes the shared conformance vectors pin
 * (`conformance/vectors/v1/fwd/`, `.../field/`) via the cross-validated core codec — nothing
 * here invents wire structure.
 *
 * Child order (RFC-0004 §B, RFC-0030 §8.3): op, dst (PATH), FIELD? selector, src (PATH), then
 *   - WRITE: payload?, and on a reply write or a forwarded subscribe one `PATH_REF_REVERSE`
 *     (`0x15`), told by its type before or after the payload
 *   - READ : nothing
 */

import { TYPE, encode, decode } from '@avatarsd-llc/libtracer';
import type { Opt, Tlv } from '@avatarsd-llc/libtracer';
import { opt, pathTlv, chainTlv, nameTlv, isReplyToken, replyPathTlv } from './tlv.js';

/**
 * @brief FWD `op` discriminant (RFC-0004 §B — the first child, a VALUE u8).
 *
 * `2` (the old `AWAIT`) and `3` (the old `REPLY`) are retired (RFC-0030 §10.1): a reply is a
 * `WRITE`, and an await is a one-shot subscription.
 */
export const FWD_OP = Object.freeze({
  READ: 0,
  WRITE: 1,
} as const);

/**
 * @brief Registered wire ERROR codes a reply write's top-level `ERROR{ VALUE u16 }` payload
 * carries (RFC-0002 §D registry — the u16 LE identity of each built-in `tr::…` error path).
 *
 * Mirrors the C++ reference `error.hpp` registry / `op_resolve.cpp`
 * `error_code()` map.
 */
export const FWD_ERROR = Object.freeze({
  FRAME_TRUNCATED: 0x0001 /**< @brief tr::frame::truncated */,
  FRAME_INVALID: 0x0002 /**< @brief tr::frame::invalid */,
  FRAME_CRC_FAIL: 0x0003 /**< @brief tr::frame::crc_fail */,
  TLV_NESTING_TOO_DEEP: 0x0010 /**< @brief tr::tlv::nesting_too_deep */,
  NOT_FOUND: 0x0020 /**< @brief tr::path::not_found */,
  INVALID_PATH: 0x0021 /**< @brief tr::path::invalid */,
  PATH_IN_USE: 0x0022 /**< @brief tr::path::in_use */,
  TYPE_MISMATCH: 0x0030 /**< @brief tr::schema::type_mismatch */,
  SCHEMA_NOT_FOUND: 0x0031 /**< @brief tr::schema::not_found */,
  BACKPRESSURE: 0x0040 /**< @brief tr::flow::backpressure */,
  TIMEOUT: 0x0041 /**< @brief tr::flow::timeout */,
  ADDRESS_SHIFT_GAP: 0x0042 /**< @brief tr::flow::address_shift_gap */,
  NOT_SUPPORTED: 0x0043 /**< @brief tr::flow::not_supported: the operation cannot be carried out in the form asked, by construction (RFC-0030 Amendment 3 rule 6) */,
  PERMISSION_DENIED: 0x0050 /**< @brief tr::access::denied */,
  TRANSPORT_DOWN: 0x0060 /**< @brief tr::transport::down */,
  VERSION_MISMATCH: 0x0070 /**< @brief tr::version::mismatch */,
} as const);

/**
 * @brief The canonical `tr::<concept>::<error>` namespace path of each
 * registered code (RFC-0002 §A/§D) — the string identity a NAME-form ERROR
 * carries.
 *
 * Mirrors the C++ reference `error.hpp` `err_path()`.
 */
export const FWD_ERROR_PATH: Readonly<Record<number, string>> = Object.freeze({
  [FWD_ERROR.FRAME_TRUNCATED]: 'tr::frame::truncated',
  [FWD_ERROR.FRAME_INVALID]: 'tr::frame::invalid',
  [FWD_ERROR.FRAME_CRC_FAIL]: 'tr::frame::crc_fail',
  [FWD_ERROR.TLV_NESTING_TOO_DEEP]: 'tr::tlv::nesting_too_deep',
  [FWD_ERROR.NOT_FOUND]: 'tr::path::not_found',
  [FWD_ERROR.INVALID_PATH]: 'tr::path::invalid',
  [FWD_ERROR.PATH_IN_USE]: 'tr::path::in_use',
  [FWD_ERROR.TYPE_MISMATCH]: 'tr::schema::type_mismatch',
  [FWD_ERROR.SCHEMA_NOT_FOUND]: 'tr::schema::not_found',
  [FWD_ERROR.BACKPRESSURE]: 'tr::flow::backpressure',
  [FWD_ERROR.TIMEOUT]: 'tr::flow::timeout',
  [FWD_ERROR.ADDRESS_SHIFT_GAP]: 'tr::flow::address_shift_gap',
  [FWD_ERROR.NOT_SUPPORTED]: 'tr::flow::not_supported',
  [FWD_ERROR.PERMISSION_DENIED]: 'tr::access::denied',
  [FWD_ERROR.TRANSPORT_DOWN]: 'tr::transport::down',
  [FWD_ERROR.VERSION_MISMATCH]: 'tr::version::mismatch',
});

const FWD_ERROR_NAME: Readonly<Record<number, string>> = Object.freeze(
  Object.fromEntries(Object.entries(FWD_ERROR).map(([k, v]) => [v, k])),
);

const FWD_ERROR_CODE_BY_PATH: Readonly<Record<string, number>> = Object.freeze(
  Object.fromEntries(Object.entries(FWD_ERROR_PATH).map(([code, path]) => [path, Number(code)])),
);

/** @brief The human name of a wire ERROR code (or `UNKNOWN(0x..)`). */
export function fwdErrorName(code: number): string {
  return FWD_ERROR_NAME[code] ?? `UNKNOWN(0x${code.toString(16)})`;
}

/** @brief The canonical `tr::…` path of a wire ERROR code (or `null` when unregistered). */
export function fwdErrorPath(code: number): string | null {
  return FWD_ERROR_PATH[code] ?? null;
}

/**
 * @brief The registered u16 code of a `tr::…` error path (RFC-0002 §A/§D), or
 * 0 when the path is not in the frozen registry.
 */
export function fwdErrorCodeForPath(path: string): number {
  return FWD_ERROR_CODE_BY_PATH[path] ?? 0;
}

/* ----------------------------------------------------------- value nodes --- */

/** @brief A 1-byte VALUE TLV node (the op discriminant, a FIELD `index_mode`). */
function valueU8(v: number): Tlv {
  return { type: TYPE.VALUE, opt: opt(), payload: Uint8Array.of(v & 0xff), children: [], trailer: null };
}

/** @brief A little-endian u32 VALUE TLV node (a FIELD `[N]` index). */
function valueU32(v: number): Tlv {
  const p = new Uint8Array(4);
  new DataView(p.buffer).setUint32(0, v >>> 0, true);
  return { type: TYPE.VALUE, opt: opt(), payload: p, children: [], trailer: null };
}

/* ----------------------------------------------------------- FIELD (0x10) --- */

/** @brief One level of a `:field` selector chain (RFC-0004 §C, one NAME + optional index). */
export interface FieldLevel {
  /** @brief The level's field name (e.g. `"subscribers"`, `"settings"`). */
  readonly name: string;
  /**
   * @brief The level's index: an element selector's `[N]`. A level with an index and no
   * {@link FieldLevel.mode} is `ELEMENT`; a `SCALAR` level decoded off the wire may carry one
   * too, and encodes it back.
   */
  readonly index?: number;
  /**
   * @brief The generation an `[N]` level names (RFC-0030 §9.7): the level then reaches the
   * entry in slot `N` only while it holds this generation. Absent, it names whatever is there.
   * Encoded only with an {@link FieldLevel.index}.
   */
  readonly generation?: number;
  /**
   * @brief `SCALAR` (no brackets, default), `ELEMENT` (`[N]` / append `[]`), or
   * `WILDCARD` (`[*]` — subscriber-path targets only).
   */
  readonly mode?: 'SCALAR' | 'ELEMENT' | 'WILDCARD';
}

/** @brief The largest slot a `FIELD` index addresses (RFC-0030 §9.7). */
export const MAX_FIELD_INDEX = 0xffff;

/**
 * @brief One `:subscribers` entry's identity: its slot and the generation it was minted
 * (RFC-0030 §9.7). An append or a replace that installs an edge answers it, and an `[N]` level
 * carrying the generation ({@link entryLevel}) names that one entry.
 */
export interface SubscriberEntry {
  /** @brief The slot index, the `N` of `:subscribers[N]`. */
  readonly slot: number;
  /** @brief The generation the entry was minted; never 0 for an entry the wire installed. */
  readonly generation: number;
}

/** @brief The `:subscribers[slot]` level naming `entry` by its generation. */
export function entryLevel(entry: SubscriberEntry): FieldLevel {
  return { name: 'subscribers', index: entry.slot, generation: entry.generation, mode: 'ELEMENT' };
}

/**
 * @brief Read an append's or a replace's result payload: one `VALUE` of exactly 8 bytes, the
 * `u32` slot then the `u32` generation, little-endian.
 *
 * Vector-pinned: `subscriber/append-returns-identity`.
 *
 * @param tlv the RESULT payload
 * @returns the entry identity
 * @throws {RangeError} when the payload is not an 8-byte `VALUE`
 */
export function decodeSubscriberEntry(tlv: Tlv | null): SubscriberEntry {
  if (!tlv || tlv.type !== TYPE.VALUE || tlv.payload.length !== 8) {
    throw new RangeError('a subscriber entry is one 8-byte VALUE');
  }
  const v = new DataView(tlv.payload.buffer, tlv.payload.byteOffset, 8);
  return { slot: v.getUint32(0, true), generation: v.getUint32(4, true) };
}

/**
 * @brief A `FIELD` selector {@link decodeField} refuses, with the registered code the C++
 * terminus answers for it: {@link FWD_ERROR}.INVALID_PATH for a malformed selector, NOT_FOUND
 * for an index that names no entry.
 */
export class FieldError extends RangeError {
  /** @brief The registered u16 ERROR code (a {@link FWD_ERROR} value). */
  readonly code: number;
  /**
   * @param code the {@link FWD_ERROR} value
   * @param message what was refused
   */
  constructor(code: number, message: string) {
    super(message);
    this.name = 'FieldError';
    this.code = code;
  }
}

/**
 * @brief Parse a `:field` selector string into its levels.
 *
 * Accepts an optional leading `:`; levels are split on `.`; each level may
 * carry a trailing `[N]`, `[]` (append), or `[*]` (wildcard).
 *
 * `":subscribers[]"` → `[{ name: "subscribers", mode: "ELEMENT" }]`;
 * `":subscribers[3]"` → `[{ name: "subscribers", index: 3, mode: "ELEMENT" }]`;
 * `":settings.app"` → `[{ name: "settings" }, { name: "app" }]`.
 *
 * @param field the selector string (with or without the leading `:`)
 * @returns the parsed levels
 * @throws {RangeError} on an empty selector or a malformed level
 */
export function parseField(field: string): FieldLevel[] {
  const body = field.startsWith(':') ? field.slice(1) : field;
  if (body.length === 0) throw new RangeError('a :field selector must name at least one level');
  return body.split('.').map((part) => {
    const m = /^([^.[\]]+)(?:\[(\*|\d*)\])?$/.exec(part);
    if (!m) throw new RangeError(`malformed :field level ${JSON.stringify(part)}`);
    const name = m[1];
    if (m[2] === undefined) return { name };
    if (m[2] === '*') return { name, mode: 'WILDCARD' as const };
    if (m[2] === '') return { name, mode: 'ELEMENT' as const };
    return { name, index: Number(m[2]), mode: 'ELEMENT' as const };
  });
}

/** @brief Build a FIELD TLV node from its levels (RFC-0004 §C). */
function fieldTlv(levels: FieldLevel[]): Tlv {
  if (levels.length < 1) throw new RangeError('a FIELD selector needs at least one level');
  if (levels.length > 8) throw new RangeError(`a FIELD selector may have at most 8 levels (got ${levels.length})`);
  const children: Tlv[] = [];
  for (const level of levels) {
    children.push(nameTlv(level.name));
    const mode = level.mode ?? (level.index !== undefined ? 'ELEMENT' : 'SCALAR');
    if (level.generation !== undefined && (mode !== 'ELEMENT' || level.index === undefined)) {
      throw new RangeError('a FIELD generation goes only on an ELEMENT level with an [N] index');
    }
    if (mode === 'WILDCARD') {
      children.push(valueU8(2)); // index_mode=WILDCARD
    } else if (mode === 'ELEMENT') {
      if (level.index !== undefined) children.push(valueU32(level.index)); // [N]
      if (level.generation !== undefined) children.push(valueU32(level.generation)); // RFC-0030 §9.7
      children.push(valueU8(1)); // index_mode=ELEMENT (append "[]" when no index)
    } else if (level.index !== undefined) {
      children.push(valueU32(level.index), valueU8(0)); // a SCALAR level that carries an index
    }
    // SCALAR with no index: just the NAME (index_mode default 0).
  }
  return { type: TYPE.FIELD, opt: opt({ pl: true }), payload: new Uint8Array(0), children, trailer: null };
}

/**
 * @brief Read a FIELD TLV back into its levels, as the C++ `selector_to_field` reads them.
 *
 * Each level is a `NAME` and then up to three `VALUE`s, read by position: none is a scalar;
 * one is the `index_mode`; two are the index and the mode; three are the index, the
 * generation and the mode. A generation is legal only between an index and an `ELEMENT`
 * mode, is exactly 4 bytes, and appears at most once in a selector (RFC-0030 §9.7).
 *
 * Vector-pinned: `field-indexed`, `field-nested`, `field-append`, `element-generation`.
 *
 * @param tlv a decoded FIELD node
 * @returns the levels
 * @throws {FieldError} with INVALID_PATH for a level that does not start with a `NAME` (a
 *   fourth `VALUE` included), a name over 64 bytes or not UTF-8, more than 8 levels, an
 *   `index_mode` outside 0..2, a generation off an `ELEMENT` index, one that is not 4 bytes, or
 *   a second one; then with NOT_FOUND for an index above {@link MAX_FIELD_INDEX} or wider than
 *   4 bytes. Where a `WILDCARD` is served is the resolver's rule, not this codec's.
 */
export function decodeField(tlv: Tlv): FieldLevel[] {
  const invalid = (why: string) => new FieldError(FWD_ERROR.INVALID_PATH, why);
  if (tlv.type !== TYPE.FIELD) throw invalid('not a FIELD');
  const uint = (v: Tlv) => v.payload.reduce((acc, b, i) => (i < 4 ? acc + b * 2 ** (8 * i) : acc), 0);
  const modes = ['SCALAR', 'ELEMENT', 'WILDCARD'] as const;
  const levels: FieldLevel[] = [];
  let generations = 0;
  let noEntry = false;
  const ch = tlv.children;
  for (let i = 0; i < ch.length; ) {
    if (ch[i].type !== TYPE.NAME) throw invalid('a FIELD level starts with a NAME');
    if (ch[i].payload.length > 64) throw invalid('a FIELD name is at most 64 bytes');
    if (levels.length === 8) throw invalid('a FIELD selector has at most 8 levels');
    let name: string;
    try {
      name = new TextDecoder('utf-8', { fatal: true }).decode(ch[i++].payload);
    } catch {
      throw invalid('a FIELD name is UTF-8');
    }
    const vals: Tlv[] = [];
    while (vals.length < 3 && ch[i]?.type === TYPE.VALUE) vals.push(ch[i++]);
    const last = vals[vals.length - 1];
    const mode = modes[last ? last.payload[0] ?? 0 : 0];
    if (mode === undefined) throw invalid('an index_mode outside 0..2');
    const index = vals.length >= 2 ? vals[0] : undefined;
    const generation = vals.length === 3 ? vals[1] : undefined;
    if (generation) {
      if (mode !== 'ELEMENT') throw invalid('a generation follows an ELEMENT index');
      if (generation.payload.length !== 4) throw invalid('a generation is exactly 4 bytes');
      generations += 1;
    }
    if (index) noEntry ||= index.payload.length > 4 || uint(index) > MAX_FIELD_INDEX;
    levels.push({
      name,
      ...(index ? { index: uint(index) } : {}),
      ...(generation ? { generation: uint(generation) } : {}),
      mode,
    });
  }
  if (generations > 1) throw invalid('a selector carries at most one generation');
  if (noEntry) throw new FieldError(FWD_ERROR.NOT_FOUND, 'the index names no entry');
  return levels;
}

/**
 * @brief Build a FIELD TLV (`type=0x10`, PL=1) from a selector string or
 * pre-parsed levels.
 *
 * Vector-pinned: `field-indexed`, `field-nested`, `field-append`.
 *
 * @param field a `:field` string (see {@link parseField}) or its levels
 * @returns the encoded FIELD TLV bytes
 */
export function encodeField(field: string | FieldLevel[]): Uint8Array {
  return encode(fieldTlv(typeof field === 'string' ? parseField(field) : field));
}

/* ------------------------------------------------------------- FWD (0x0F) --- */

/** @brief Request to build a {@link encodeFwd} frame. `op` selects the child layout. */
export interface FwdRequest {
  /** @brief The operation (a {@link FWD_OP} value). */
  readonly op: number;
  /**
   * @brief Forward route: the destination path segments, or the packed body of a chain a reply
   * taught (RFC-0030 §8.7, `learnedChain` in `./tlv.ts`), spelled verbatim as the PATH `dst`.
   *
   * A body is NOT validated: it may hold any record, escapes included. Pass only a body
   * `learnedChain` returned, or one you built to the PATH grammar yourself.
   */
  readonly dst: string[] | Uint8Array;
  /**
   * @brief The PATH `src`: the requester's reply path, its reply endpoint's segments followed by
   * one reply token (a segment beginning `~o`, RFC-0030 §9.1), when it wants a reply; the empty
   * array, the empty `PATH`, when it wants none (RFC-0030 §8.5).
   *
   * Only the last segment may be a token; every other one is checked as an ordinary segment.
   * A non-empty `src` with no token is no requester's seed (RFC-0030 §8.2 admits none): it is
   * the accumulated route a forwarding hop carries, which the builder spells for vectors and
   * stand-ins of such a hop.
   */
  readonly src: string[];
  /** @brief Optional `:field` selector (string or levels). */
  readonly field?: string | FieldLevel[];
  /**
   * @brief Optional payload — a complete TLV's encoded bytes (a VALUE to WRITE, a SUBSCRIBER to
   * subscribe). Embedded verbatim. A READ carries none.
   */
  readonly payload?: Uint8Array;
}

/** @brief Build the FWD child node for an embedded payload (decode the caller's TLV bytes). */
function payloadNode(payload: Uint8Array): Tlv {
  return decode(payload);
}

/** @brief A FWD TLV node over its children. */
function fwdTlv(children: Tlv[]): Uint8Array {
  return encode({ type: TYPE.FWD, opt: opt({ pl: true }), payload: new Uint8Array(0), children, trailer: null });
}

/**
 * @brief Build a FWD TLV (`type=0x0F`, PL=1) — a request (RFC-0004 §B, RFC-0030 §8.2).
 *
 * The children are assembled in the normative order for the request's `op`.
 * Vector-pinned: `fwd-read`, `fwd-write-value`, `fwd-write-subscriber-field`,
 * `subscriber/append-idempotent`, `subscriber/append-composed-target-drops-token`.
 *
 * @param req the operation, routes, and optional selector/payload
 * @returns the encoded FWD TLV bytes (one complete frame)
 * @throws {RangeError} for an op other than READ or WRITE, a READ with a payload, or a
 *   segment the addressing rules refuse
 */
export function encodeFwd(req: FwdRequest): Uint8Array {
  if (req.op !== FWD_OP.READ && req.op !== FWD_OP.WRITE) {
    throw new RangeError(`FWD op ${req.op} is not READ or WRITE (AWAIT and REPLY are retired)`);
  }
  if (req.op === FWD_OP.READ && req.payload !== undefined) throw new RangeError('a READ carries no payload');
  const children: Tlv[] = [valueU8(req.op), req.dst instanceof Uint8Array ? chainTlv(req.dst) : pathTlv(req.dst)];
  if (req.field !== undefined) {
    children.push(fieldTlv(typeof req.field === 'string' ? parseField(req.field) : req.field));
  }
  children.push(replyPathTlv(req.src));
  if (req.payload !== undefined) children.push(payloadNode(req.payload));
  return fwdTlv(children);
}

/**
 * @brief Build a reply write (RFC-0030 §8.3): `FWD{ WRITE, dst, src=<empty>, 0x15?, payload }`,
 * the frame a terminus answers a request with.
 *
 * The client never sends one; a stand-in responder or a test does. The `0x15` child goes before
 * the payload, where the reference terminus puts it.
 *
 * Vector-pinned: `fwd-reply-result`, `fwd-reply-error`, `reply-0x15-forward-chain`,
 * `subscriber/append-returns-identity`.
 *
 * @param dst     the request's `src` as it arrived, the reply token last
 * @param payload the outcome: the value read, the empty `STATUS`, an entry identity, or a
 *                top-level `ERROR` (RFC-0030 §8.6)
 * @param reverse the packed body of the `0x15` chain back to the responder, seeded with its
 *                element for the vertex it applied the request to (§8.7); omitted, no child
 * @returns the encoded FWD TLV bytes
 */
export function encodeReplyWrite(dst: string[], payload: Uint8Array, reverse?: Uint8Array): Uint8Array {
  const children: Tlv[] = [valueU8(FWD_OP.WRITE), replyPathTlv(dst), replyPathTlv([])];
  if (reverse !== undefined) {
    children.push({ type: TYPE.PATH_REF_REVERSE, opt: opt(), payload: reverse, children: [], trailer: null });
  }
  children.push(payloadNode(payload));
  return fwdTlv(children);
}

/* --------------------------------------------------------------- decoding --- */

/** @brief A decoded FWD frame, its children parsed positionally (RFC-0004 §B order). */
export interface ParsedFwd {
  /** @brief The opcode (`op & 0x3F`), a {@link FWD_OP} value or a retired or unknown one. */
  readonly op: number;
  /** @brief The `dst` route child — a `PATH` (a `0x14 PATH_REF` is refused, RFC-0029 S1). */
  readonly dst: Tlv;
  /** @brief The optional FIELD selector child (or `null`). */
  readonly field: Tlv | null;
  /** @brief The `src` route child — a `PATH`; the empty one on a reply write and a delivery. */
  readonly src: Tlv;
  /**
   * @brief The one payload TLV child (a WRITE's value, a reply write's outcome), or `null`.
   * Only a WRITE carries one.
   */
  readonly payload: Tlv | null;
  /**
   * @brief The `PATH_REF_REVERSE` (`0x15`) child, or `null`: a `PATH` body of PAIR and NAME
   * records, one per receiving node. On a reply write it is the forward chain back to the
   * responder (RFC-0030 §8.7); on a forwarded subscribe, the way back to the subscriber
   * (RFC-0029 §7.1).
   *
   * Identified by its TYPE, never by its position: it may stand before or after the payload.
   * A client never emits it on a request.
   */
  readonly reverse: Tlv | null;
}

/**
 * @brief The opcode field of the `op` byte — bits 5-0.
 *
 * Bits 7-6 are reserved: no client sets them, a forwarder routes on the masked opcode, and
 * the terminus refuses a set bit (#2245).
 */
export const FWD_OPCODE_MASK = 0x3f;

const u8 = (t: Tlv): number => (t.payload.length > 0 ? t.payload[0] : 0);

/**
 * @brief Parse an already-decoded FWD {@link Tlv} positionally (RFC-0004 §B).
 *
 * Past `src`, a WRITE holds at most one payload and at most one `0x15` child, in either order.
 * A READ holds nothing past `src`. Any other opcode is parsed through `src`, and what follows is
 * not read.
 *
 * @throws {RangeError} when a required child is missing, or a WRITE or READ carries more
 *   than that
 */
export function parseFwdTlv(fwd: Tlv): ParsedFwd {
  if (fwd.type !== TYPE.FWD) throw new RangeError(`not a FWD TLV (type 0x${fwd.type.toString(16)})`);
  const ch = fwd.children;
  let i = 0;
  if (ch[i]?.type !== TYPE.VALUE) throw new RangeError('FWD: missing op VALUE child');
  // The opcode is `op & 0x3F`, read the way a forwarder reads it (bits 7-6 reserved).
  const op = u8(ch[i++]) & FWD_OPCODE_MASK;
  // One address form: a PATH, whose PAIR records a binding carries and never interprets.
  // A retired 0x14 PATH_REF is not a PATH, so it is refused here like any other type.
  if (ch[i]?.type !== TYPE.PATH) throw new RangeError('FWD: missing dst PATH child');
  const dst = ch[i++];
  let field: Tlv | null = null;
  if (ch[i]?.type === TYPE.FIELD) field = ch[i++];
  if (ch[i]?.type !== TYPE.PATH) throw new RangeError('FWD: missing src PATH child');
  const src = ch[i++];

  let payload: Tlv | null = null;
  let reverse: Tlv | null = null;
  if (op === FWD_OP.WRITE || op === FWD_OP.READ) {
    for (const c of ch.slice(i)) {
      const isReverse = c.type === TYPE.PATH_REF_REVERSE;
      if (isReverse ? reverse !== null : payload !== null || op === FWD_OP.READ) {
        throw new RangeError(`FWD: an extra ${isReverse ? 'PATH_REF_REVERSE' : 'payload'} child`);
      }
      if (isReverse) reverse = c;
      else payload = c;
    }
  }
  return { op, dst, field, src, payload, reverse };
}

/**
 * @brief Decode a complete FWD frame's bytes into its parsed children.
 *
 * @param bytes one complete FWD TLV frame
 * @returns the parsed FWD
 * @throws if the bytes do not decode, or are not a FWD
 */
export function decodeFwd(bytes: Uint8Array): ParsedFwd {
  return parseFwdTlv(decode(bytes));
}

/**
 * @brief Is `fwd` a reply write (RFC-0030 §8.3) — a `WRITE` whose `dst` ends in a reply token
 * (reference/03 §Reserved segment prefix)?
 *
 * The test reads the `dst`'s last record only, so a `dst` that a node spelled with a PAIR before
 * the token still reads as one. Whether the reply MATCHES a pending request is the requester's
 * rule (§9.2), not this codec's; {@link LibtracerClient} refuses every such PAIR-spelled reply,
 * because a reply path is spelled in NAMEs (RFC-0030 §8.2) and it compares the `dst` with the
 * NAMEs its request seeded.
 */
export function isReplyWrite(fwd: ParsedFwd): boolean {
  return fwd.op === FWD_OP.WRITE && replyTokenOf(fwd.dst) !== null;
}

/**
 * @brief The reply token a `dst` PATH ends in, or `null` when its last record is not one.
 *
 * Records are walked by their lengths, escapes included, so a chain-spelled head does not hide
 * the token.
 */
export function replyTokenOf(dst: Tlv): string | null {
  if (dst.type !== TYPE.PATH) return null;
  const body = dst.payload;
  let at = 0;
  let last = -1;
  while (at < body.length) {
    last = at;
    at += body[at] === 0 ? 3 + (body[at + 2] ?? 0) : 1 + body[at];
  }
  if (last < 0 || at !== body.length || body[last] === 0) return null;
  let text: string;
  try {
    text = new TextDecoder('utf-8', { fatal: true }).decode(body.subarray(last + 1, at));
  } catch {
    return null;
  }
  return isReplyToken(text) ? text : null;
}

/**
 * @brief The `ERROR` TLV a reply write carries as its outcome (RFC-0030 §8.6), or `null`.
 *
 * The one error spelling is a **top-level** `ERROR` payload. An `ERROR` inside a `STATUS` is
 * not one: to a recorded `READ` it is the value read, and to a `WRITE` it is no result at all
 * (vector `fwd/reply-error-wrapped-not-an-error`).
 */
function replyErrorTlv(reply: ParsedFwd): Tlv | null {
  return reply.payload?.type === TYPE.ERROR ? reply.payload : null;
}

/**
 * @brief The registered wire ERROR code of a reply write's top-level `ERROR{ VALUE u16, … }`
 * payload per RFC-0002 (or 0 when the payload is no `ERROR`, or one whose identity is the
 * string-form NAME — see {@link replyErrorPath}).
 *
 * The identity is the ERROR's FIRST child (RFC-0002 §C); a `DESCRIPTION` after it is detail
 * (vector `fwd/fwd-reply-error-with-description`).
 */
export function replyErrorCode(reply: ParsedFwd): number {
  const id = replyErrorTlv(reply)?.children[0];
  if (id?.type === TYPE.VALUE && id.payload.length === 2) {
    return id.payload[0] | (id.payload[1] << 8); // u16 LE registered code
  }
  return 0;
}

/**
 * @brief The string-form `tr::…` identity of a reply write's top-level `ERROR{ NAME utf8-path }`
 * payload per RFC-0002 (or `null` when the payload is no `ERROR`, or one with a registered-code
 * identity — see {@link replyErrorCode}).
 */
export function replyErrorPath(reply: ParsedFwd): string | null {
  const id = replyErrorTlv(reply)?.children[0];
  if (id?.type === TYPE.NAME) return new TextDecoder().decode(id.payload);
  return null;
}

/** @brief Re-export Opt so consumers building raw nodes do not need the core import. */
export type { Opt };
