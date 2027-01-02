// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief Replays the `noise/` conformance vectors of reference/23 §13.12 and Appendix A against
 * the TypeScript Noise WebSocket client, byte for byte.
 *
 * - `xxpsk3-browser-claim`, `ik-browser-session`, `ikpsk2-link-up`: the handshake layer alone,
 *   in both roles: every message, the handshake hash and both transport keys.
 * - `ws-xxpsk3-claim-transcript`, `ws-ik-transcript`, `ws-handshake-transcript`: the client,
 *   driven by the transcript's server messages, sends exactly the transcript's client messages;
 *   the RFC 6455 frame bytes are checked with the package's codec and the transcript's masks.
 * - `ws-challenge-replay-ik`, `ws-challenge-replay`: a first message replayed on a connection
 *   whose challenge differs is refused, at the static key's tag after one X25519 (IK), or at the
 *   MAC with none (IKpsk2).
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { NoiseWsClient, NOISE_WS_SUBPROTOCOL } from '../dist/noise/index.js';
import { HandshakeState, PROLOGUE, concat, x25519Public } from '../dist/noise/handshake.js';
import { decodeFrame, encodeClientFrame, Opcode } from '../dist/ws.js';
import { MockSocket, TestResponder, hex, scripted, toHex, vector } from './noise-helpers.mjs';

/** @brief Run one identity case through the handshake layer in both roles. */
function handshakeCase(name, pattern, { prologue, withType = true } = {}) {
  const v = vector(name, 'identity.json');
  const i = v.inputs;
  const pro = prologue ?? hex(i.prologue);
  const iKey = { privateKey: hex(i.initiator_static_private), publicKey: x25519Public(hex(i.initiator_static_private)) };
  const rKey = { privateKey: hex(i.responder_static_private), publicKey: x25519Public(hex(i.responder_static_private)) };
  assert.equal(toHex(iKey.publicKey), v.derived.initiator_static_public);
  assert.equal(toHex(rKey.publicKey), v.derived.responder_static_public);
  const psk = i.psk ? hex(i.psk) : undefined;
  const ini = new HandshakeState({
    pattern,
    initiator: true,
    prologue: pro,
    staticKey: iKey,
    remoteStatic: pattern === 'XXpsk3' ? undefined : rKey.publicKey,
    psk,
    ephemeral: () => hex(i.initiator_ephemeral_private),
  });
  const res = new HandshakeState({
    pattern,
    initiator: false,
    prologue: pro,
    staticKey: rKey,
    psk,
    ephemeral: () => hex(i.responder_ephemeral_private),
  });
  const payloads = [i.msg1_payload, i.msg2_payload, i.msg3_payload].filter((p) => p !== undefined);
  const msgs = [];
  payloads.forEach((p, n) => {
    const [w, r] = n % 2 === 0 ? [ini, res] : [res, ini];
    const m = w.writeMessage(hex(p));
    assert.equal(toHex(r.readMessage(m)), p, `${name}: message ${n + 1} payload`);
    msgs.push(m);
  });
  assert.equal(toHex(ini.handshakeHash), toHex(res.handshakeHash));
  const [k1, k2] = ini.split();
  const [r1, r2] = res.split();
  assert.equal(toHex(k1), toHex(r1));
  assert.equal(toHex(k2), toHex(r2));
  return { v, msgs, hash: ini.handshakeHash, k_i2r: k1, k_r2i: k2, withType };
}

test('handshake layer: xxpsk3-browser-claim, ik-browser-session and ikpsk2-link-up (Appendix A)', () => {
  for (const [name, pattern] of [
    ['xxpsk3-browser-claim', 'XXpsk3'],
    ['ik-browser-session', 'IK'],
    ['ikpsk2-link-up', 'IKpsk2'],
  ]) {
    const { v, msgs, hash, k_i2r, k_r2i } = handshakeCase(name, pattern);
    // The identity.json messages carry the type byte (and, for msg1 of a PSK pattern, the
    // UDP trailer); the Noise bytes are what lies between.
    msgs.forEach((m, n) => {
      const full = v.outputs[`msg${n + 1}`];
      assert.equal(full.slice(2, 2 + m.length * 2), toHex(m), `${name}: msg${n + 1} Noise bytes`);
    });
    assert.equal(toHex(hash), v.outputs.handshake_hash, `${name}: handshake hash`);
    assert.equal(toHex(k_i2r), v.outputs.k_i2r, `${name}: k_i2r`);
    assert.equal(toHex(k_r2i), v.outputs.k_r2i, `${name}: k_r2i`);
  }
});

/**
 * @brief Drive a NoiseWsClient with a WebSocket transcript: deliver each s2c message, collect
 * what the client sends, and check both against the transcript.
 */
async function replayTranscript(caseName, identityName, options, afterUp) {
  const ws = vector(caseName, 'ws.json');
  const id = vector(identityName, 'identity.json');
  const i = id.inputs;
  assert.equal(ws.subprotocol, NOISE_WS_SUBPROTOCOL);
  assert.equal(toHex(concat(PROLOGUE, hex(ws.inputs.challenge))), ws.inputs.prologue);

  const client = new NoiseWsClient('ws://vector.invalid/', {
    WebSocket: MockSocket,
    staticPrivateKey: hex(i.initiator_static_private),
    randomBytes: scripted(i.initiator_ephemeral_private),
    verify: (rs) => toHex(rs) === id.derived.responder_static_public && 'board',
    ...options(i),
  });
  const delivered = [];
  client.onFrame((f) => delivered.push(toHex(f)));
  const up = client.connect();
  const sock = MockSocket.last;
  assert.equal(sock.offered, NOISE_WS_SUBPROTOCOL, 'the client offers tracer-noise-v2');
  sock.open();

  let c2s = 0;
  const maskOf = (m) => Number.parseInt(m, 16);
  for (const f of ws.frames) {
    if (f.dir === 's2c') {
      // The server frame decodes, with the package's codec, to the transcript's payload.
      const dec = decodeFrame(hex(f.bytes));
      assert.equal(toHex(dec.frame.payload), f.payload);
      sock.deliver(f.payload);
      continue;
    }
    if (c2s >= sock.sent.length) afterUp?.(client);
    assert.ok(c2s < sock.sent.length, `${caseName}: the client sent c2s message ${c2s + 1}`);
    assert.equal(toHex(sock.sent[c2s]), f.payload, `${caseName}: c2s message ${c2s + 1} byte for byte`);
    assert.equal(toHex(encodeClientFrame(Opcode.BINARY, sock.sent[c2s], maskOf(f.mask))), f.bytes, 'frame bytes');
    c2s++;
  }
  // Every c2s message of the transcript, in order; a transcript that ends at the second message
  // is followed by the client's confirmation, which the caller checks.
  const n = ws.expected.c2s_messages.length;
  assert.deepEqual(sock.sent.slice(0, n).map(toHex), ws.expected.c2s_messages, `${caseName}: every c2s message`);
  return { client, up, sock, ws, delivered };
}

test('ws-xxpsk3-claim-transcript: a browser claim over WebSocket, byte for byte', async () => {
  const { client, up, ws } = await replayTranscript(
    'ws-xxpsk3-claim-transcript',
    'xxpsk3-browser-claim',
    (i) => ({ psk: hex(i.psk), firstCounter: BigInt(i.msg1_counter_decimal), credential: hex(i.msg3_payload).subarray(1) }),
  );
  await up;
  assert.equal(client.state, 'up', 'the acknowledgement made the session current');
  assert.equal(client.subject, 'board');
  assert.equal(toHex(client.handshakeHash), ws.expected.handshake_hash);
  assert.equal(toHex(client.remoteStatic), vector('xxpsk3-browser-claim', 'identity.json').derived.responder_static_public);
  assert.deepEqual(Object.values(client.stats).filter((n) => n !== 0), []);
  client.close();
});

test('ws-ik-transcript: a later session with IK, byte for byte', async () => {
  const id = vector('ik-browser-session', 'identity.json');
  const { client, up, sock, ws } = await replayTranscript('ws-ik-transcript', 'ik-browser-session', (i) => ({
    remoteStatic: hex(id.derived.responder_static_public),
    credential: hex(i.msg1_payload).subarray(1),
  }));
  // The transcript ends at the second message: the client has confirmed (its sending session
  // exists) and waits for the acknowledgement. The confirmation is ik-browser-session's.
  assert.equal(client.sending, true);
  assert.equal(client.state, 'dialing');
  assert.equal(toHex(sock.sent[1]), id.outputs.confirmation, 'the confirmation');
  sock.deliver(id.outputs.acknowledgement);
  await up;
  assert.equal(client.state, 'up');
  assert.equal(toHex(client.handshakeHash), ws.expected.handshake_hash);
  // The transport datagrams equal ik-browser-session's (reference/23 §13.12).
  const frames = [];
  client.onFrame((f) => frames.push(toHex(f)));
  client.send(hex(id.inputs.frame_i2r));
  assert.equal(toHex(sock.sent[2]), id.outputs.datagram_i2r);
  sock.deliver(id.outputs.datagram_r2i);
  assert.deepEqual(frames, [id.inputs.frame_r2i]);
  client.close();
});

test('ws-handshake-transcript: the device family (IKpsk2) over WebSocket, byte for byte', async () => {
  const id = vector('ikpsk2-link-up', 'identity.json');
  const { client, up, ws, delivered } = await replayTranscript(
    'ws-handshake-transcript',
    'ikpsk2-link-up',
    (i) => ({
      family: 'device',
      psk: hex(i.psk),
      remoteStatic: hex(id.derived.responder_static_public),
      firstCounter: BigInt(i.msg1_counter_decimal),
      credential: hex(i.msg1_payload).subarray(1),
    }),
    (c) => c.send(hex(id.inputs.frame_i2r)),
  );
  await up;
  assert.equal(toHex(client.handshakeHash), ws.expected.handshake_hash);
  assert.deepEqual(delivered, [id.inputs.frame_r2i], 'the server frame is delivered');
  client.close();
});

test('ws-challenge-replay-ik: refused at the static key tag after exactly one X25519', () => {
  const ws = vector('ws-challenge-replay-ik', 'ws.json');
  const id = vector('ik-browser-session', 'identity.json');
  const responder = new TestResponder({
    staticPrivate: hex(id.inputs.responder_static_private),
    challenge: hex(ws.inputs.challenge),
    random: () => {
      throw new Error('no ephemeral key is drawn');
    },
    verify: () => assert.fail('no verifier call'),
  });
  responder.start();
  const [first] = ws.expected.c2s_messages;
  assert.equal(responder.receive(hex(first)), 'tag');
  const r = ws.expected.responder;
  assert.equal(responder.stats.noise_handshake_failed, r.noise_handshake_failed);
  assert.equal(responder.stats.x25519, r.x25519);
  assert.equal(responder.stats.verifier_calls, r.verifier_calls);
  assert.equal(responder.pending, null, 'no handshake slot');
  assert.deepEqual(responder.out.map(toHex), r.sent);
});

test('ws-challenge-replay: an IKpsk2 first message is refused at the MAC, with no X25519', () => {
  const ws = vector('ws-challenge-replay', 'ws.json');
  const id = vector('ikpsk2-link-up', 'identity.json');
  const responder = new TestResponder({
    staticPrivate: hex(id.inputs.responder_static_private),
    psk: hex(id.inputs.psk),
    challenge: hex(ws.inputs.challenge),
    random: () => assert.fail('no ephemeral key is drawn'),
  });
  responder.start();
  assert.equal(responder.receive(hex(ws.expected.c2s_messages[0])), 'mac');
  const r = ws.expected.responder;
  assert.equal(responder.stats.noise_handshake_failed, r.noise_handshake_failed);
  assert.equal(responder.stats.noise_handshake_replayed, r.noise_handshake_replayed);
  assert.equal(responder.stats.x25519, r.x25519);
  assert.deepEqual(responder.out.map(toHex), r.sent);
});

test('the client replays ws-challenge-replay-ik from the other side: a recorded first message under a new challenge is not what it sends', () => {
  // The client never reuses a first message: on a connection with another challenge the same
  // keys give different bytes, so a recording cannot stand in for it.
  const ws = vector('ws-challenge-replay-ik', 'ws.json');
  const id = vector('ik-browser-session', 'identity.json');
  const client = new NoiseWsClient('ws://vector.invalid/', {
    WebSocket: MockSocket,
    staticPrivateKey: hex(id.inputs.initiator_static_private),
    remoteStatic: hex(id.derived.responder_static_public),
    credential: hex(id.inputs.msg1_payload).subarray(1),
    randomBytes: scripted(id.inputs.initiator_ephemeral_private),
    verify: () => true,
  });
  client.connect().catch(() => {});
  const sock = MockSocket.last;
  sock.open();
  sock.deliver(ws.inputs.challenge);
  assert.equal(sock.sent.length, 1);
  assert.notEqual(toHex(sock.sent[0]), ws.expected.c2s_messages[0]);
  assert.equal(toHex(sock.sent[0]).slice(0, 66), ws.expected.c2s_messages[0].slice(0, 66), 'same type and e.pub');
  client.close();
});
