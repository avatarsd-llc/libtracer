// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief TLVs to JSON for tool results, and typed JSON values to VALUE payload bytes.
 *
 * Nothing here interprets application data beyond the leaf types RFC-0010 Amendment 5 names
 * (`bool`, `u8`…`u64`, `i8`…`i64`, `f32`, `f64`, `utf8`, `bytes`), little-endian.
 */

import { TYPE } from '@avatarsd-llc/libtracer';
import type { Tlv } from '@avatarsd-llc/libtracer';
import { FwdError } from '@avatarsd-llc/libtracer-client';

/** @brief A TLV as a tool result shows it. */
export interface RenderedTlv {
  /** @brief The registry name of its type, or its code as `0xNN` for an unregistered one. */
  type: string;
  /** @brief Opaque payload as hex, cut at the render cap. */
  hex?: string;
  /** @brief The payload as text, when it is valid printable UTF-8. */
  text?: string;
  /** @brief Payload length in bytes. */
  bytes?: number;
  /** @brief Whether `hex` was cut at the render cap. */
  truncated?: boolean;
  /** @brief A structured TLV's children. */
  children?: RenderedTlv[];
}

const TYPE_NAME: Record<number, string> = Object.fromEntries(Object.entries(TYPE).map(([k, v]) => [v, k]));
const UTF8 = new TextDecoder('utf-8', { fatal: true });

/**
 * @brief Render @p tlv for a result: type name, payload (hex, and text when printable) or children.
 * @param tlv      the decoded TLV
 * @param maxBytes payload bytes rendered per TLV; the rest is cut and marked
 */
export function renderTlv(tlv: Tlv, maxBytes: number): RenderedTlv {
  const type = TYPE_NAME[tlv.type] ?? `0x${tlv.type.toString(16).padStart(2, '0')}`;
  if (tlv.opt.pl) return { type, children: tlv.children.map((c) => renderTlv(c, maxBytes)) };
  const out: RenderedTlv = { type, bytes: tlv.payload.length };
  const shown = tlv.payload.subarray(0, maxBytes);
  out.hex = hex(shown);
  if (shown.length < tlv.payload.length) out.truncated = true;
  const text = printable(tlv.payload.length <= maxBytes ? tlv.payload : shown);
  if (text !== null && tlv.payload.length > 0) out.text = text;
  return out;
}

/** @brief Lowercase hex of @p bytes. */
export function hex(bytes: Uint8Array): string {
  let s = '';
  for (const b of bytes) s += b.toString(16).padStart(2, '0');
  return s;
}

/** @brief @p bytes as text when they are valid UTF-8 with no control characters but tab and newline. */
function printable(bytes: Uint8Array): string | null {
  try {
    const s = UTF8.decode(bytes);
    // eslint-disable-next-line no-control-regex
    return /[\u0000-\u0008\u000b-\u001f\u007f]/.test(s) ? null : s;
  } catch {
    return null;
  }
}

/** @brief The leaf types a write accepts (RFC-0010 Amendment 5). */
export const LEAF_TYPES = ['bool', 'u8', 'u16', 'u32', 'u64', 'i8', 'i16', 'i32', 'i64', 'f32', 'f64', 'utf8', 'bytes'] as const;

/** @brief One of {@link LEAF_TYPES}. */
export type LeafType = (typeof LEAF_TYPES)[number];

/**
 * @brief Encode @p value as @p type's payload bytes, little-endian. `bytes` takes a hex string;
 * `u64` / `i64` take a decimal string or a safe integer.
 * @throws {RangeError} when the value does not fit the type
 */
export function encodeLeaf(type: LeafType, value: unknown): Uint8Array {
  if (type === 'utf8') {
    if (typeof value !== 'string') throw new RangeError('a utf8 value is a string');
    return new TextEncoder().encode(value);
  }
  if (type === 'bytes') {
    if (typeof value !== 'string' || !/^([0-9a-fA-F]{2})*$/.test(value)) throw new RangeError('a bytes value is an even-length hex string');
    return Uint8Array.from(value.match(/../g) ?? [], (h) => parseInt(h, 16));
  }
  if (type === 'bool') {
    if (typeof value !== 'boolean') throw new RangeError('a bool value is true or false');
    return Uint8Array.of(value ? 1 : 0);
  }
  const width = Number(type.slice(1)) / 8;
  const out = new Uint8Array(width);
  const dv = new DataView(out.buffer);
  if (type === 'f32' || type === 'f64') {
    if (typeof value !== 'number') throw new RangeError(`a ${type} value is a number`);
    if (type === 'f32') dv.setFloat32(0, value, true);
    else dv.setFloat64(0, value, true);
    return out;
  }
  let n: bigint;
  try {
    if (typeof value === 'number' && Number.isSafeInteger(value)) n = BigInt(value);
    else if (typeof value === 'string' && /^-?[0-9]+$/.test(value)) n = BigInt(value);
    else throw new Error();
  } catch {
    throw new RangeError(`a ${type} value is an integer (a decimal string for 64-bit)`);
  }
  const bits = BigInt(width * 8);
  const signed = type.startsWith('i');
  const lo = signed ? -(1n << (bits - 1n)) : 0n;
  const hi = signed ? (1n << (bits - 1n)) - 1n : (1n << bits) - 1n;
  if (n < lo || n > hi) throw new RangeError(`${value} does not fit ${type}`);
  const u = BigInt.asUintN(Number(bits), n);
  for (let i = 0; i < width; i++) out[i] = Number((u >> BigInt(8 * i)) & 0xffn);
  return out;
}

/**
 * @brief The leaf type a vertex's `:schema` intent document declares for writes: its top-level
 * `write:` key, else its `type:` key. `null` when the schema carries no document or neither key
 * names a leaf type.
 *
 * The document is YAML restricted to a JSON-compatible subset (reference/05 §The `:schema` read);
 * only those two top-level scalar keys are read, as `key: value` or JSON `"key": "value"`.
 */
export function schemaWriteType(schema: Tlv): LeafType | null {
  const kids = schema.children;
  for (let i = 0; i + 1 < kids.length; i++) {
    if (kids[i].type !== TYPE.NAME || printable(kids[i].payload) !== 'doc') continue;
    const doc = printable(kids[i + 1].payload);
    if (doc === null) return null;
    for (const key of ['write', 'type']) {
      const m = doc.match(new RegExp(`^"?${key}"?\\s*:\\s*"?([a-z0-9]+)"?\\s*,?\\s*$`, 'm'));
      if (m && (LEAF_TYPES as readonly string[]).includes(m[1])) return m[1] as LeafType;
    }
    return null;
  }
  return null;
}

/** @brief An error as a tool result reports it. */
export interface RenderedError {
  /** @brief Who refused: the node (`node`), this server's configuration (`server`), or the local client/link (`client`). */
  source: 'node' | 'server' | 'client';
  /** @brief The message. */
  message: string;
  /** @brief The registered u16 wire ERROR code, for a node refusal. */
  code?: number;
  /** @brief Its symbolic name (`PERMISSION_DENIED`, `BACKPRESSURE`, ...), for a node refusal. */
  codeName?: string;
  /** @brief Its `tr::<concept>::<error>` path, when known. */
  path?: string | null;
}

/** @brief Render @p err faithfully: a node's ERROR reply keeps its code, name and path. */
export function renderError(err: unknown, serverRefusal: boolean): RenderedError {
  if (err instanceof FwdError) return { source: 'node', message: err.message, code: err.code, codeName: err.codeName, path: err.path };
  const message = err instanceof Error ? err.message : String(err);
  return { source: serverRefusal ? 'server' : 'client', message };
}
