#!/usr/bin/env node
// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief `libtracer-mcp`: the stdio MCP server, with the stream tools.
 * `npx @avatarsd-llc/libtracer-mcp [--allow-write] [--allow-remote] [--allow-launch] [--config <file>]`.
 *
 * stdout carries only JSON-RPC; diagnostics go to stderr.
 */

import { readFileSync } from 'node:fs';
import { configFrom } from './config.js';
import { dialWs } from './dial.js';
import { LibtracerMcpServer, serveStdio } from './server.js';
import { registerStreamTools } from './stream-tools.js';

const pkg = JSON.parse(readFileSync(new URL('../package.json', import.meta.url), 'utf8')) as { version: string };
try {
  const server = new LibtracerMcpServer(configFrom(process.argv.slice(2), process.env, dialWs), pkg.version);
  const hub = registerStreamTools(server);
  // However the server ends, no launched process group outlives it.
  process.on('exit', () => hub.runs.closeAll());
  for (const sig of ['SIGINT', 'SIGTERM', 'SIGHUP'] as const) process.once(sig, () => process.exit(130));
  await serveStdio(server, process.stdin, process.stdout);
} catch (err) {
  process.stderr.write(`libtracer-mcp: ${err instanceof Error ? err.message : String(err)}\n`);
  process.exitCode = 2;
}
