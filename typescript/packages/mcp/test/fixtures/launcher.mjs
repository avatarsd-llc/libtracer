// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief A server that launches `emit.mjs grandchild` with no sandbox, prints the run's pid and
 * its orphan guard as one JSON line, then waits to be killed. `stream.test.mjs` SIGKILLs it and
 * checks the run dies with it. Arguments: a config file naming node and a workdir.
 */

import { LibtracerMcpServer, DEFAULT_CAPS, loadPolicy, policyFrom, registerStreamTools } from '../../dist/index.js';

const [file, emit] = process.argv.slice(2);
const endpoints = loadPolicy(file);
const stream = policyFrom(file, endpoints, false, true);
const server = new LibtracerMcpServer({ allowWrite: false, requestTimeoutMs: 1000, caps: DEFAULT_CAPS, policy: endpoints, dial: async () => ({}), stream });
const hub = registerStreamTools(server, () => undefined);
const r = await server.handle({ jsonrpc: '2.0', id: 1, method: 'tools/call', params: { name: 'run_open', arguments: { program: 'node', args: [emit, 'grandchild'] } } });
process.stdout.write(`${JSON.stringify({ pid: r.result.structuredContent.pid, orphanGuard: hub.runs.orphanGuard, error: r.result.structuredContent.error })}\n`);
setInterval(() => {}, 1000);
