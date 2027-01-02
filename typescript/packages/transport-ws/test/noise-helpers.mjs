// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief Test helpers for the Noise WebSocket client: the conformance vector loader, a
 * scripted in-memory WebSocket, and a minimal test-only responder (reference/23 §13.8, §13.11)
 * built on the package's own handshake layer. The responder exists to drive the client's
 * behaviour; it is not shipped.
 */

import { timingSafeEqual } from 'node:crypto';
import { readFileSync } from 'node:fs';
import { fileURLToPath } from 'node:url';
import { HandshakeError, HandshakeState, PROLOGUE, concat, u64le } from '../dist/noise/handshake.js';
import {
  DATAGRAM,
  NOISE_WS_SUBPROTOCOL,
  TransportSession,
  firstMessageMac,
  macKey,
  readU64le,
} from '../dist/noise/session.js';
import { x25519Public } from '../dist/noise/handshake.js';

const VECTORS = fileURLToPath(new URL('../../../../conformance/vectors/v1/noise/', import.meta.url));

/** @brief Load `conformance/vectors/v1/noise/<name>/<file>`. */
export function vector(name, file) {
  return JSON.parse(readFileSync(`${VECTORS}${name}/${file}`, 'utf8'));
}

/** @brief Hex to bytes. */
export const hex = (s) => Uint8Array.from(Buffer.from(s, 'hex'));
/** @brief Bytes to hex. */
export const toHex = (b) => Buffer.from(b).toString('hex');

/** @brief A random source that returns the given values in order, then fails. */
export function scripted(...values) {
  const queue = values.map((v) => (typeof v === 'string' ? hex(v) : v));
  return (n) => {
    const v = queue.shift();
    if (!v || v.length !== n) throw new Error('scripted random source exhausted');
    return v.slice();
  };
}

/** @brief A counting random source (deterministic, distinct outputs), for behaviour tests. */
export function counting(seed = 1) {
  let i = seed;
  return (n) => {
    const out = new Uint8Array(n);
    new DataView(out.buffer).setUint32(0, i++, true);
    out[n - 1] = 0x5a;
    return out;
  };
}

/**
 * @brief An in-memory WHATWG-shaped WebSocket. `sent` collects what the client sends; the
 * test drives `open()`, `deliver()` and `remoteClose()`.
 */
export class MockSocket {
  static last = null;
  constructor(url, protocols, options) {
    this.url = url;
    this.offered = protocols;
    this.options = options;
    this.binaryType = 'blob';
    this.protocol = '';
    this.extensions = '';
    this.bufferedAmount = 0;
    this.sent = [];
    this.closed = false;
    this.onopen = this.onmessage = this.onclose = this.onerror = null;
    MockSocket.last = this;
    MockSocket.onCreate?.(this);
  }
  send(data) {
    if (this.closed) throw new Error('send on a closed socket');
    this.sent.push(Uint8Array.from(data));
    this.peer?.(Uint8Array.from(data));
  }
  close() {
    if (this.closed) return;
    this.closed = true;
    this.onclose?.({});
  }
  open(protocol = NOISE_WS_SUBPROTOCOL, extensions = '') {
    this.protocol = protocol;
    this.extensions = extensions;
    this.onopen?.({});
  }
  deliver(bytes) {
    const b = typeof bytes === 'string' ? hex(bytes) : bytes;
    this.onmessage?.({ data: b.buffer.slice(b.byteOffset, b.byteOffset + b.byteLength) });
  }
  deliverText(s) {
    this.onmessage?.({ data: s });
  }
  remoteClose() {
    this.close();
  }
}

/**
 * @brief A test-only responder on one connection: it sends the challenge, admits XXpsk3 and
 * IKpsk2 first messages by MAC and counter, and IK ones by the tag (reference/23 §13.8,
 * §13.11), confirms, acknowledges, answers empties and echoes frames through `onFrame`.
 */
export class TestResponder {
  constructor({ staticPrivate, psk, challenge, random, verify = () => true, phaseOverride, credential }) {
    this.s = { privateKey: staticPrivate, publicKey: x25519Public(staticPrivate) };
    this.psk = psk;
    this.kMac = psk ? macKey(psk) : null;
    this.challenge = challenge;
    this.random = random;
    this.verify = verify;
    this.credential = credential ?? new Uint8Array(0);
    this.phaseOverride = phaseOverride;
    this.lastCounter = 0n;
    this.current = null;
    this.pending = null;
    this.remoteStatic = null;
    this.out = [];
    this.stats = { noise_handshake_failed: 0, noise_handshake_replayed: 0, noise_retransmits: 0, verifier_calls: 0, x25519: 0 };
    this.frames = [];
    this.onFrame = null;
  }
  /** @brief Its first data message: the challenge. */
  start() {
    this.send(this.challenge);
  }
  send(b) {
    this.out.push(b);
    this.wire?.(b);
  }
  receive(d) {
    const t = d[0];
    if (t === DATAGRAM.XXPSK3_1 || t === DATAGRAM.IKPSK2_1) return this.first(d, t === DATAGRAM.XXPSK3_1 ? 'XXpsk3' : 'IKpsk2');
    if (t === DATAGRAM.IK_1) return this.first(d, 'IK');
    if (t === DATAGRAM.XXPSK3_3) return this.third(d);
    if (t === DATAGRAM.TRANSPORT_0 || t === DATAGRAM.TRANSPORT_1) return this.transport(d);
    return undefined;
  }
  first(d, pattern) {
    let body = d;
    if (pattern !== 'IK') {
      body = d.subarray(0, d.length - 24);
      const counterBytes = d.subarray(d.length - 24, d.length - 16);
      const mac = d.subarray(d.length - 16);
      const want = firstMessageMac(this.kMac, this.challenge, body, counterBytes);
      if (!timingSafeEqual(want, mac)) {
        this.stats.noise_handshake_failed++;
        return 'mac';
      }
      const counter = readU64le(counterBytes, 0);
      if (counter === this.lastCounter) {
        this.stats.noise_retransmits++;
        return 'duplicate';
      }
      if (counter < this.lastCounter) {
        this.stats.noise_handshake_replayed++;
        return 'replay';
      }
      this.lastCounter = counter;
    }
    const hs = new HandshakeState({
      pattern,
      initiator: false,
      prologue: concat(PROLOGUE, this.challenge),
      staticKey: this.s,
      psk: pattern === 'IK' ? undefined : this.psk,
      ephemeral: () => this.random(32),
    });
    let payload;
    try {
      payload = hs.readMessage(body.subarray(1));
    } catch (e) {
      this.stats.x25519 += hs.x25519Ops;
      if (!(e instanceof HandshakeError)) throw e;
      this.stats.noise_handshake_failed++;
      return 'tag';
    }
    this.hs = hs;
    if (pattern === 'XXpsk3') {
      this.send(concat(Uint8Array.of(DATAGRAM.XXPSK3_2), hs.writeMessage(concat(Uint8Array.of(this.flags()), this.credential))));
      return 'second';
    }
    const rs = hs.remoteStatic;
    const rekey = (payload[0] & 1) === 0 && this.current;
    if (rekey) {
      if (payload.length !== 1 || !timingSafeEqual(rs, this.remoteStatic)) {
        this.stats.noise_handshake_failed++;
        return 'rekey-mismatch';
      }
    } else {
      this.stats.verifier_calls++;
      if (!this.verify(rs, payload.subarray(1))) return 'refused';
    }
    const type = pattern === 'IK' ? DATAGRAM.IK_2 : DATAGRAM.IKPSK2_2;
    const second = concat(Uint8Array.of(type), hs.writeMessage(Uint8Array.of(this.flags())));
    this.makePending(rs); // before the send: the in-memory peer answers synchronously
    this.send(second);
    return 'second';
  }
  flags() {
    const phase = this.phaseOverride ?? (this.current ? this.current.phase ^ 1 : 0);
    return phase | (this.current ? 0 : 2);
  }
  third(d) {
    const payload = this.hs.readMessage(d.subarray(1));
    const rs = this.hs.remoteStatic;
    this.stats.verifier_calls++;
    if (!this.verify(rs, payload.subarray(1))) return 'refused';
    this.makePending(rs);
    return 'pending';
  }
  makePending(rs) {
    const [i2r, r2i] = this.hs.split();
    const phase = this.phaseOverride ?? (this.current ? this.current.phase ^ 1 : 0);
    this.pending = { session: new TransportSession(phase, r2i, i2r), rs };
  }
  transport(d) {
    const phase = d[0] & 1;
    let session = null;
    let promoted = false;
    if (this.pending && this.pending.session.phase === phase) {
      session = this.pending.session;
      promoted = true;
    } else if (this.current && this.current.phase === phase) {
      session = this.current;
    }
    if (!session) return 'stale';
    const r = session.open(d);
    if (!r.ok) return r.counter;
    if (promoted) {
      this.current = session;
      this.remoteStatic = this.pending.rs;
      this.pending = null;
    }
    if (r.plaintext.length === 0) {
      this.send(this.current.seal(new Uint8Array(0)));
      return 'empty';
    }
    this.frames.push(r.plaintext);
    this.onFrame?.(r.plaintext, (reply) => this.send(this.current.seal(reply)));
    return 'frame';
  }
}

/**
 * @brief Wire a {@link MockSocket} to a {@link TestResponder}: the socket opens with the
 * agreed subprotocol, the responder sends its challenge, and each side's sends reach the other.
 */
export function pair(socket, responder, { deliver = true } = {}) {
  responder.wire = (b) => deliver && socket.deliver(b);
  socket.peer = (b) => responder.receive(b);
  socket.open();
  responder.start();
}

export { u64le, NOISE_WS_SUBPROTOCOL };
