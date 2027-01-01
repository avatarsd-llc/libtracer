// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The stdio server against the reference MCP client (`@modelcontextprotocol/sdk`, a dev
 * dependency only): initialize, tools/list, tools/call (a result and an error result), a
 * JSON-RPC error for an unknown method, and cancellation (#3687, ruling 474).
 *
 * The bin runs as a child process, as an MCP host runs it. A WebSocket server in this process
 * fronts the in-memory stand-in node, so a tools/call reaches a node with no C++ build.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { createServer } from 'node:net';
import { fileURLToPath } from 'node:url';
import { WebSocketServer } from 'ws';
import { Client } from '@modelcontextprotocol/sdk/client/index.js';
import { StdioClientTransport } from '@modelcontextprotocol/sdk/client/stdio.js';
import { EmptyResultSchema, McpError } from '@modelcontextprotocol/sdk/types.js';
import { standInNode } from '../../../examples/stand-in-node.mjs';

const CLI = fileURLToPath(new URL('../dist/cli.js', import.meta.url));

/** @brief A ws server fronting a fresh stand-in node; resolves `{ url, close }`. */
function wsNode() {
  const node = standInNode();
  const wss = new WebSocketServer({ host: '127.0.0.1', port: 0 });
  wss.on('connection', (sock) =>
    sock.on('message', (data) => node.handle(new Uint8Array(data), (b) => sock.send(b))),
  );
  return new Promise((resolve) =>
    wss.on('listening', () =>
      resolve({ url: `ws://127.0.0.1:${wss.address().port}`, close: () => new Promise((r) => wss.close(r)) }),
    ),
  );
}

/** @brief A TCP listener that accepts and never answers, so a WebSocket dial to it hangs. */
function silentListener() {
  const held = [];
  const srv = createServer((s) => held.push(s));
  return new Promise((resolve) =>
    srv.listen(0, '127.0.0.1', () =>
      resolve({
        url: `ws://127.0.0.1:${srv.address().port}`,
        close: () => {
          for (const s of held) s.destroy();
          return new Promise((r) => srv.close(r));
        },
      }),
    ),
  );
}

test('the reference MCP client: initialize, tools/list, tools/call, errors', async () => {
  const node = await wsNode();
  const client = new Client({ name: 'conformance', version: '0.0.0' });
  await client.connect(new StdioClientTransport({ command: process.execPath, args: [CLI, '--allow-write'], stderr: 'inherit' }));
  try {
    assert.equal(client.getServerVersion().name, 'libtracer-mcp');
    assert.ok(client.getServerCapabilities().tools, 'the server declares tools');
    await client.ping();

    const { tools } = await client.listTools();
    assert.equal(tools.length, 11);
    assert.ok(tools.every((t) => t.inputSchema.type === 'object'));

    const opened = await client.callTool({ name: 'connect', arguments: { name: 'n', url: node.url } });
    assert.notEqual(opened.isError, true, JSON.stringify(opened));
    const wrote = await client.callTool({ name: 'write', arguments: { connection: 'n', path: '/v', type: 'u16', value: 513 } });
    assert.notEqual(wrote.isError, true, JSON.stringify(wrote));
    const read = await client.callTool({ name: 'read', arguments: { connection: 'n', path: '/v' } });
    assert.equal(read.structuredContent.value.hex, '0102');
    assert.equal(read.content[0].type, 'text');
    assert.deepEqual(JSON.parse(read.content[0].text), read.structuredContent, 'text and structured content agree');

    // A node refusal is a tool result with isError, not a protocol error.
    const miss = await client.callTool({ name: 'read', arguments: { connection: 'n', path: '/none' } });
    assert.equal(miss.isError, true);
    assert.equal(miss.structuredContent.error.codeName, 'NOT_FOUND');
    const noTool = await client.callTool({ name: 'no_such_tool', arguments: {} });
    assert.equal(noTool.isError, true);

    // An unknown method is a JSON-RPC error.
    await assert.rejects(client.request({ method: 'no/such' }, EmptyResultSchema), (err) => err instanceof McpError && err.code === -32601);
  } finally {
    await client.close();
    await node.close();
  }
});

test('the reference MCP client: a cancelled call rejects, and the server carries on', async () => {
  const silent = await silentListener();
  const client = new Client({ name: 'conformance', version: '0.0.0' });
  await client.connect(new StdioClientTransport({ command: process.execPath, args: [CLI], stderr: 'inherit' }));
  try {
    const ac = new AbortController();
    const pending = client.callTool({ name: 'connect', arguments: { name: 'x', url: silent.url } }, undefined, { signal: ac.signal });
    setTimeout(() => ac.abort('test cancels'), 100);
    await assert.rejects(pending);
    const { tools } = await client.listTools();
    assert.equal(tools.length, 11, 'the server answers after a cancellation');
  } finally {
    await client.close();
    await silent.close();
  }
});

test('a cancelled request gets no response on the wire', async () => {
  const silent = await silentListener();
  const child = spawn(process.execPath, [CLI], { stdio: ['pipe', 'pipe', 'inherit'] });
  const lines = [];
  let buf = '';
  child.stdout.setEncoding('utf8');
  child.stdout.on('data', (d) => {
    buf += d;
    let nl;
    while ((nl = buf.indexOf('\n')) !== -1) {
      lines.push(JSON.parse(buf.slice(0, nl)));
      buf = buf.slice(nl + 1);
    }
  });
  const send = (m) => child.stdin.write(JSON.stringify({ jsonrpc: '2.0', ...m }) + '\n');
  try {
    send({ id: 1, method: 'initialize', params: { protocolVersion: '2025-06-18', capabilities: {}, clientInfo: { name: 't', version: '0' } } });
    send({ method: 'notifications/initialized' });
    send({ id: 7, method: 'tools/call', params: { name: 'connect', arguments: { name: 'x', url: silent.url } } });
    send({ id: 8, method: 'tools/call', params: { name: 'connect', arguments: { name: 'y', url: silent.url } } });
    send({ method: 'notifications/cancelled', params: { requestId: 7, reason: 'test' } });
    // Both dials give up at the 5 s dial deadline; only the uncancelled one answers.
    const deadline = Date.now() + 9000;
    while (!lines.some((l) => l.id === 8) && Date.now() < deadline) await new Promise((r) => setTimeout(r, 50));
    await new Promise((r) => setTimeout(r, 300));
    assert.ok(lines.some((l) => l.id === 8), 'the uncancelled request is answered');
    assert.ok(!lines.some((l) => l.id === 7), 'the cancelled request is not');
  } finally {
    child.stdin.end();
    const killer = setTimeout(() => child.kill('SIGKILL'), 3000);
    await new Promise((r) => child.once('exit', r));
    clearTimeout(killer);
    await silent.close();
  }
});
