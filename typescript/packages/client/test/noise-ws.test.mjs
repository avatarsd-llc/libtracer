// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2027 avatarsd LLC

/**
 * @brief A LibtracerClient over the Noise WebSocket client (`@avatarsd-llc/libtracer-ws/noise`,
 * #2297) on a real loopback socket: a claim, then a write and a read through the stand-in node,
 * answered by the transport package's test-only responder.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { WebSocketServer, WebSocket } from 'ws';
import { NoiseWsClient, NOISE_WS_SUBPROTOCOL, generateStaticKey } from '@avatarsd-llc/libtracer-ws/noise';
import { LibtracerClient, encodeValue } from '../dist/index.js';
import { TestResponder, counting, hex, toHex } from '../../transport-ws/test/noise-helpers.mjs';
import { standInNode } from '../../../examples/stand-in-node.mjs';

const PSK = hex('1f1e1d1c1b1a191817161514131211100f0e0d0c0b0a09080706050403020100');
const BOARD = hex('c09c1cd72097760101ae219a64a71cd7d7af5146e44e427c6692245783e5f27a');
let nonceSeed = 0x700;

/** @brief A fresh challenge datagram per connection. */
function challenge() {
  const c = new Uint8Array(17);
  c[0] = 0x08;
  new DataView(c.buffer).setUint32(1, nonceSeed++, true);
  return c;
}

test('a LibtracerClient writes and reads through a Noise link on a real socket', async () => {
  const node = standInNode();
  const wss = new WebSocketServer({
    host: '127.0.0.1',
    port: 0,
    perMessageDeflate: false,
    handleProtocols: (protocols) => (protocols.has(NOISE_WS_SUBPROTOCOL) ? NOISE_WS_SUBPROTOCOL : false),
  });
  await new Promise((resolve) => wss.once('listening', resolve));
  wss.on('connection', (sock) => {
    const responder = new TestResponder({ staticPrivate: BOARD, psk: PSK, challenge: challenge(), random: counting(31) });
    responder.wire = (b) => sock.send(b, { binary: true });
    responder.onFrame = (f, reply) => node.handle(f, reply);
    sock.on('message', (data, isBinary) => isBinary && responder.receive(new Uint8Array(data)));
    responder.start();
  });
  const tab = generateStaticKey();
  const boardKey = toHex(new TestResponder({ staticPrivate: BOARD, challenge: challenge() }).s.publicKey);
  const link = new NoiseWsClient(`ws://127.0.0.1:${wss.address().port}`, {
    // The ws package takes the client's third argument: maxPayload = maxFrame + 25, no deflate.
    WebSocket,
    staticPrivateKey: tab.privateKey,
    psk: PSK,
    maxFrame: 1000,
    verify: (key) => toHex(key) === boardKey && 'board',
  });
  await link.connect();
  const client = new LibtracerClient(link);
  await client.write('/sensor/temp', encodeValue(Uint8Array.of(42)));
  assert.equal((await client.read('/sensor/temp')).payload[0], 42);

  // A message above maxFrame + 25 is refused by the socket before it is buffered; ws closes
  // the connection, which is the session boundary.
  let closed;
  const gone = new Promise((resolve) => link.onClose((cause) => resolve((closed = cause))));
  for (const sock of wss.clients) sock.send(new Uint8Array(1026), { binary: true });
  await gone;
  assert.ok(closed);
  assert.equal(link.state, 'dormant');
  await new Promise((resolve) => wss.close(resolve));
});
