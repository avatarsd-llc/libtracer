// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief FWD (0x0F) / FIELD (0x10) builders + decoder for the libtracer client
 * SDK (#56, RFC-0004, ADR-0034/0035).
 *
 * RFC-0004 §3 pins the remote-operation envelope the conservative ADR-0034
 * slice deferred: a self-describing FWD frame carries a
 * `read`/`write`/`await`/`subscribe` to a path-as-route, and a FWD{REPLY}
 * routes the result back. These builders produce the EXACT bytes the shared
 * conformance vectors pin (`tests/conformance/vectors/v1/fwd/`, `.../field/`)
 * via the cross-validated core codec — nothing here invents wire structure.
 *
 * Child order (RFC-0004 §B): op, dst (PATH), FIELD? selector, src (PATH), then
 *   - REPLY:  kind (VALUE u8), payload?
 *   - WRITE:  payload?
 *   - AWAIT:  await_timeout? (VALUE u64 ns), a hint the terminus MAY ignore; the deadline is
 *     the requester's own (RFC-0004 Amendment 3)
 *   - READ :  nothing
 */

import { TYPE, encode, decode } from '@avatarsd-llc/libtracer';
import type { Opt, Tlv } from '@avatarsd-llc/libtracer';
import { opt, pathTlv, chainTlv, nameTlv, firstChild } from './tlv.js';

/** @brief FWD `op` discriminant (RFC-0004 §B — the first child, a VALUE u8). */
export const FWD_OP = Object.freeze({
  READ: 0,
  WRITE: 1,
  AWAIT: 2,
  REPLY: 3,
} as const);

/** @brief FWD{REPLY} `kind` discriminant (RFC-0004 §D — a VALUE u8 after `src`). */
export const FWD_KIND = Object.freeze({
  RESULT: 0,
  ERROR: 1,
} as const);

/**
 * @brief Registered wire ERROR codes for a `kind=ERROR` reply's
 * `STATUS{ ERROR{ VALUE u16 } }` payload (RFC-0002 §D registry — the u16 LE
 * identity of each built-in `tr::…` error path).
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

/** @brief A 1-byte VALUE TLV node (the op / kind discriminants). */
function valueU8(v: number): Tlv {
  return { type: TYPE.VALUE, opt: opt(), payload: Uint8Array.of(v & 0xff), children: [], trailer: null };
}

/** @brief A little-endian u32 VALUE TLV node (a FIELD `[N]` index). */
function valueU32(v: number): Tlv {
  const p = new Uint8Array(4);
  new DataView(p.buffer).setUint32(0, v >>> 0, true);
  return { type: TYPE.VALUE, opt: opt(), payload: p, children: [], trailer: null };
}

/** @brief A little-endian u64 VALUE TLV node (the AWAIT `await_timeout` ns). */
function valueU64(v: bigint): Tlv {
  const p = new Uint8Array(8);
  new DataView(p.buffer).setBigUint64(0, v, true);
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
   * taught (RFC-0029 §6.2, `learnedChain` in `./tlv.ts`), spelled verbatim as the PATH `dst`.
   *
   * A body is NOT validated: it may hold any record, escapes included. Pass only a body
   * `learnedChain` returned, or one you built to the PATH grammar yourself.
   */
  readonly dst: string[] | Uint8Array;
  /** @brief Accumulated return route: the originator's reply endpoint segments (the PATH `src`). */
  readonly src: string[];
  /** @brief Optional `:field` selector (string or levels). */
  readonly field?: string | FieldLevel[];
  /**
   * @brief Optional payload — a complete TLV's encoded bytes (a VALUE to WRITE,
   * a SUBSCRIBER to subscribe, the RESULT/STATUS of a REPLY). Embedded verbatim.
   */
  readonly payload?: Uint8Array;
  /** @brief REPLY only — the reply {@link FWD_KIND}. */
  readonly kind?: number;
  /**
   * @brief AWAIT only — the `await_timeout` in ns, a hint the terminus MAY ignore.
   *
   * The deadline is the requester's own (RFC-0004 Amendment 3): the caller ends its wait on
   * its own clock, and a core responder never answers `TIMEOUT`. Absent, no hint is sent.
   */
  readonly awaitTimeoutNs?: bigint;
}

/** @brief Build the FWD child node for an embedded payload (decode the caller's TLV bytes). */
function payloadNode(payload: Uint8Array): Tlv {
  return decode(payload);
}

/**
 * @brief Build a FWD TLV (`type=0x0F`, PL=1) — the remote-operation envelope
 * (RFC-0004 §B).
 *
 * The children are assembled in the normative order for the request's `op`.
 * Vector-pinned: `fwd-read`, `fwd-write-value`, `fwd-await-timeout`,
 * `fwd-write-subscriber-field`, `fwd-reply-result`, `fwd-reply-error`.
 *
 * @param req the operation, routes, and optional selector/payload/kind/timeout
 * @returns the encoded FWD TLV bytes (one complete frame)
 */
export function encodeFwd(req: FwdRequest): Uint8Array {
  const children: Tlv[] = [valueU8(req.op), req.dst instanceof Uint8Array ? chainTlv(req.dst) : pathTlv(req.dst)];
  if (req.field !== undefined) {
    children.push(fieldTlv(typeof req.field === 'string' ? parseField(req.field) : req.field));
  }
  children.push(pathTlv(req.src));

  if (req.op === FWD_OP.REPLY) {
    children.push(valueU8(req.kind ?? FWD_KIND.RESULT));
    if (req.payload !== undefined) children.push(payloadNode(req.payload));
  } else if (req.op === FWD_OP.WRITE) {
    if (req.payload !== undefined) children.push(payloadNode(req.payload));
  } else if (req.op === FWD_OP.AWAIT) {
    if (req.awaitTimeoutNs !== undefined) children.push(valueU64(req.awaitTimeoutNs));
  }

  const fwd: Tlv = {
    type: TYPE.FWD,
    opt: opt({ pl: true }),
    payload: new Uint8Array(0),
    children,
    trailer: null,
  };
  return encode(fwd);
}

/* --------------------------------------------------------------- decoding --- */

/** @brief A decoded FWD frame, its children parsed positionally (RFC-0004 §B order). */
export interface ParsedFwd {
  /** @brief The operation (a {@link FWD_OP} value). */
  readonly op: number;
  /** @brief The `dst` route child — a `PATH` (a `0x14 PATH_REF` is refused, RFC-0029 S1). */
  readonly dst: Tlv;
  /** @brief The optional FIELD selector child (or `null`). */
  readonly field: Tlv | null;
  /**
   * @brief The `src` route child — a `PATH`. On a REPLY it is the learned chain: the target's
   * PAIR plus one element per relaying hop (RFC-0029 §6.2), PAIRs being escape records.
   */
  readonly src: Tlv;
  /** @brief The reply {@link FWD_KIND} (REPLY frames only, else `null`). */
  readonly kind: number | null;
  /** @brief The payload TLV child (WRITE payload / REPLY result / RESULT VALUE), or `null`. */
  readonly payload: Tlv | null;
  /** @brief The AWAIT `await_timeout` ns (else `null`). */
  readonly awaitTimeoutNs: bigint | null;
  /**
   * @brief The reverse-direction list a FORWARDED subscribe carries — a `PATH_REF_REVERSE`
   * (`0x15`) whose body is a `PATH` body of PAIR and NAME records, one per hop, grown by
   * every forwarder with no flag (RFC-0029 §7.1); else `null`.
   *
   * Identified by its TYPE, never by its position: a WRITE's payload is whatever stands in
   * the payload slot as long as it is not this code. The origin never emits the child, so
   * this is `null` on every frame a client builds.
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

/** @brief Parse an already-decoded FWD {@link Tlv} positionally (RFC-0004 §B). */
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

  let kind: number | null = null;
  let payload: Tlv | null = null;
  let awaitTimeoutNs: bigint | null = null;
  if (op === FWD_OP.REPLY) {
    if (ch[i]?.type === TYPE.VALUE) kind = u8(ch[i++]);
    if (i < ch.length) payload = ch[i++];
  } else if (op === FWD_OP.WRITE) {
    // The reverse list is told from the payload by its TYPE: only 0x15 is the list.
    if (i < ch.length && ch[i].type !== TYPE.PATH_REF_REVERSE) payload = ch[i++];
  } else if (op === FWD_OP.AWAIT) {
    if (ch[i]?.type === TYPE.VALUE && ch[i].payload.length >= 8) {
      awaitTimeoutNs = new DataView(ch[i].payload.buffer, ch[i].payload.byteOffset, 8).getBigUint64(0, true);
      i++;
    }
  }
  // Every forwarded subscribe carries it, with no flag (RFC-0029 §7.1).
  const reverse = ch[i]?.type === TYPE.PATH_REF_REVERSE ? ch[i] : null;
  return { op, dst, field, src, kind, payload, awaitTimeoutNs, reverse };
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
 * @brief The ERROR TLV of a `kind=ERROR` reply's STATUS payload, or `null`.
 *
 * The **first ERROR child of the STATUS, at whatever position** — never
 * `children[0]`. reference/05 §`0x09` gives a STATUS "one or more ERROR TLVs
 * and optional DESCRIPTION text" and pins no order over them; RFC-0002 §C pins
 * position only one level down, INSIDE the ERROR ("its first child is the
 * identity"). Demanding position 0 here therefore refuses a documented STATUS
 * shape and answers code 0 — indistinguishable from a STATUS carrying no ERROR
 * at all, so a peer's typed failure reads as no failure information.
 *
 * Vector-pinned by `fwd/fwd-reply-error-after-description` (the DESCRIPTION
 * written first), which the Rust binding pins against the same bytes so the
 * two cores cannot drift apart on it again (#878).
 *
 * A bare ERROR payload, with no STATUS wrapper, answers `null`: `STATUS{ ERROR }`
 * is the one error-reply spelling (RFC-0004 erratum 2026-10-08, vector
 * `fwd/reply-error-bare-ignored`).
 */
function replyErrorTlv(reply: ParsedFwd): Tlv | null {
  const status = reply.payload;
  if (status && status.type === TYPE.STATUS) return firstChild(status, TYPE.ERROR);
  return null;
}

/**
 * @brief The registered wire ERROR code of a `kind=ERROR` reply's
 * `STATUS{ ERROR{ VALUE u16 } }` payload per RFC-0002 (or 0 when absent, or
 * when the ERROR carries the string-form NAME identity — see
 * {@link replyErrorPath}).
 */
export function replyErrorCode(reply: ParsedFwd): number {
  const err = replyErrorTlv(reply);
  const id = err?.children[0];
  if (id?.type === TYPE.VALUE && id.payload.length >= 2) {
    return id.payload[0] | (id.payload[1] << 8); // u16 LE registered code
  }
  return 0;
}

/**
 * @brief The string-form `tr::…` identity of a `kind=ERROR` reply's
 * `STATUS{ ERROR{ NAME utf8-path } }` payload per RFC-0002 (or `null` when the
 * reply carries no ERROR, or a registered-code identity — see
 * {@link replyErrorCode}).
 */
export function replyErrorPath(reply: ParsedFwd): string | null {
  const err = replyErrorTlv(reply);
  const id = err?.children[0];
  if (id?.type === TYPE.NAME) return new TextDecoder().decode(id.payload);
  return null;
}

/** @brief Re-export Opt so consumers building raw nodes do not need the core import. */
export type { Opt };
