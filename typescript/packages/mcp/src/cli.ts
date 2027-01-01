#!/usr/bin/env node
// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief `libtracer-mcp`: the stdio MCP server. `npx @avatarsd-llc/libtracer-mcp [--allow-write]`.
 *
 * stdout carries only JSON-RPC; diagnostics go to stderr.
 */

import { readFileSync } from 'node:fs';
import { configFrom } from './config.js';
import { dialWs } from './dial.js';
import { LibtracerMcpServer, serveStdio } from './server.js';

const pkg = JSON.parse(readFileSync(new URL('../package.json', import.meta.url), 'utf8')) as { version: string };
try {
  const server = new LibtracerMcpServer(configFrom(process.argv.slice(2), process.env, dialWs), pkg.version);
  await serveStdio(server, process.stdin, process.stdout);
} catch (err) {
  process.stderr.write(`libtracer-mcp: ${err instanceof Error ? err.message : String(err)}\n`);
  process.exitCode = 2;
}
