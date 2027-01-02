// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Shared builders for tests that play the responder: the reply write a terminus answers
 * a request with (RFC-0030 §8.3) and the outcomes it carries (§8.6).
 */

import { encode, TYPE } from '@avatarsd-llc/libtracer';
import { decodeFwd, encodeReplyWrite, pathSegments } from '../dist/index.js';

const node = (type, payload, children = []) => ({
  type,
  opt: { pl: children.length > 0, ts: false, cr: false, ll: false, cw: false, tf: false },
  payload,
  children,
  trailer: null,
});

/** @brief The empty `STATUS`, a WRITE's acknowledgement. */
export const ACK = Uint8Array.of(TYPE.STATUS, 0x00, 0x00, 0x00);

/** @brief A top-level `ERROR{ VALUE u16 code }`, the one error outcome. */
export function errorOutcome(code) {
  return encode(node(TYPE.ERROR, new Uint8Array(0), [node(TYPE.VALUE, Uint8Array.of(code & 0xff, code >> 8))]));
}

/** @brief The 8-byte entry identity a `:subscribers` append answers. */
export function entryOutcome(slot, generation) {
  const p = new Uint8Array(8);
  const v = new DataView(p.buffer);
  v.setUint32(0, slot, true);
  v.setUint32(4, generation, true);
  return encode(node(TYPE.VALUE, p));
}

/** @brief The request's `src` segments, its reply path, token last. */
export function replyPathOf(request) {
  return pathSegments(decodeFwd(request).src);
}

/**
 * @brief The reply write answering @p request (its bytes) with @p outcome, addressed to the
 * request's `src` as the responder received it.
 */
export function replyTo(request, outcome, reverse) {
  return encodeReplyWrite(replyPathOf(request), outcome, reverse);
}
