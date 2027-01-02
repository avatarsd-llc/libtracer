// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @file
 * @brief A stand-in for the remote node the client examples talk to. NOT an example.
 *
 * The TypeScript packages are a codec and a client: there is no TS node to answer
 * a request. So that each example can stay on its one concept and still run with no
 * C++ build, this answers the operations they use, in memory: READ (or `NOT_FOUND`),
 * WRITE (store, then deliver to subscribers), a `:subscribers[]` append that names no target,
 * answered with the new entry's slot and generation, and a clear of one entry by that identity
 * (every other field write is `NOT_FOUND`). Each answer is a reply write to the request's `src`
 * (RFC-0030 §8.3); a request whose `src` is empty gets none. Against a real node the same
 * client code runs unchanged.
 */

import { encode, TYPE } from '@avatarsd-llc/libtracer';
import {
  decodeFwd,
  decodeField,
  encodeFwd,
  encodeReplyWrite,
  isReplyToken,
  FieldError,
  pathSegments,
  FWD_OP,
  FWD_ERROR,
} from '@avatarsd-llc/libtracer-client';

/** @brief A TLV node literal: structured when it has children. */
const node = (type, payload, children = []) => ({
  type,
  opt: { pl: children.length > 0, ts: false, cr: false, ll: false, cw: false, tf: false },
  payload: children.length > 0 ? new Uint8Array(0) : payload,
  children,
  trailer: null,
});

/** @brief A top-level `ERROR{ VALUE u16 code }`, the one error outcome (RFC-0030 §8.6). */
const errorOf = (code) => encode(node(TYPE.ERROR, null, [node(TYPE.VALUE, Uint8Array.of(code & 0xff, code >> 8))]));

/** @brief The empty `STATUS`, a write's acknowledgement. */
const ACK = Uint8Array.of(TYPE.STATUS, 0, 0, 0);

/** @brief The 8-byte VALUE an append answers: the entry's u32 slot, then its u32 generation (RFC-0030 §9.7). */
const entryValue = (slot, generation) => {
  const raw = new Uint8Array(8);
  new DataView(raw.buffer).setUint32(0, slot, true);
  new DataView(raw.buffer).setUint32(4, generation, true);
  return encode(node(TYPE.VALUE, raw));
};

/** @brief Create an empty stand-in node. */
export function standInNode() {
  const store = new Map(); // '/sensor/temp' -> encoded VALUE
  const subscribers = new Map(); // '/sensor/temp' -> [{ target, send, generation } | null], by slot
  let generations = 0; // the last entry generation minted; never 0 for an entry

  /** @brief Answer one inbound frame from a peer; `send` puts a frame back on that peer's link. */
  function handle(bytes, send) {
    const req = decodeFwd(bytes);
    const dst = pathSegments(req.dst);
    const key = '/' + dst.join('/');
    const src = pathSegments(req.src);
    // The answer goes to the request's src, the requester's reply path; an empty one wants none.
    const reply = (outcome) => src.length > 0 && send(encodeReplyWrite(src, outcome));
    const fail = (code) => reply(errorOf(code));

    if (req.op === FWD_OP.READ) {
      const value = store.get(key);
      return value ? reply(value) : fail(FWD_ERROR.NOT_FOUND);
    }
    if (req.op === FWD_OP.WRITE && req.field) {
      // Two field writes are served: `:subscribers[]` appends a SUBSCRIBER into the first free
      // slot (it names no target, so the request's `src` over this link, without its reply
      // token, is the target, RFC-0021 Amendment 4; this node has no vertex or link a spelled
      // target could name), and `:subscribers[N]` carrying a generation clears that one entry
      // (the payload is the empty STATUS). Anything else names nothing here.
      let levels;
      try {
        levels = decodeField(req.field);
      } catch (e) {
        if (e instanceof FieldError) return fail(e.code);
        throw e;
      }
      const [level, ...rest] = levels;
      if (rest.length > 0 || level.name !== 'subscribers') {
        return fail(FWD_ERROR.NOT_FOUND);
      }
      const subs = subscribers.get(key) ?? [];
      const append = level.mode === 'ELEMENT' && level.index === undefined;
      if (append && req.payload?.type === TYPE.SUBSCRIBER) {
        if (req.payload.children.some((c) => c.type === TYPE.PATH)) return fail(FWD_ERROR.NOT_FOUND);
        const target = isReplyToken(src.at(-1) ?? '') ? src.slice(0, -1) : src;
        const free = subs.indexOf(null);
        const slot = free === -1 ? subs.length : free;
        subs[slot] = { target, send, generation: ++generations };
        subscribers.set(key, subs);
        return reply(entryValue(slot, generations));
      }
      const entry = subs[level.index];
      const clear = req.payload?.type === TYPE.STATUS && req.payload.children.length === 0;
      if (clear && entry && entry.generation === level.generation) {
        subs[level.index] = null;
        return reply(ACK);
      }
      return fail(FWD_ERROR.NOT_FOUND);
    }
    if (req.op === FWD_OP.WRITE) {
      const value = encode(req.payload);
      store.set(key, value);
      reply(ACK);
      // A delivery is an unacknowledged write: its src is empty (RFC-0030 §8.5).
      for (const sub of (subscribers.get(key) ?? []).filter(Boolean))
        sub.send(encodeFwd({ op: FWD_OP.WRITE, dst: sub.target, src: [], payload: value }));
    }
  }

  /** @brief An in-memory `ClientTransport` wired straight to this node. */
  function loopback() {
    let receiver = null;
    return {
      send: (frame) => queueMicrotask(() => handle(frame, (b) => receiver?.(b))),
      onFrame: (r) => (receiver = r),
    };
  }

  return { handle, loopback };
}
