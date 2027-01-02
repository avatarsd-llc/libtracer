// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief #409 / ADR-0044 pt 3 — the client-side topology projection, against the REAL
 * cyclic mesh (#408).
 *
 * The mesh testbed is the right proving ground precisely because it contains a
 * deliberate physical cycle (a→b→c→a). That cycle is what separates the two modes:
 *
 *   - **pre-identity** — there is no way to know a node and its own orbit are one device, so
 *     the walk cannot terminate on its own and `maxDepth` is the only bound. This test
 *     asserts that degradation EXACTLY, rather than hiding it: the walk is bounded,
 *     `truncated` is true, `authoritative` is false, and node count grows with depth.
 *     Note `complete` is a DIFFERENT question (#676) — this walk drops no read, so it
 *     is complete while being non-authoritative.
 *     That is the executable argument for #406.
 *   - **with identity** — nodes collapse, the cycle closes, and the walk terminates on
 *     its own. `identify()` reads the REAL RFC-0011 `:identity` facet (#406): each node
 *     is started with a distinct `--identity` key, and the walk dedups on those bytes.
 *     Note what it does NOT need: credentials. The facet is pre-auth (§C.2), which is
 *     precisely the position a setup edge is in when it meets a network for the first
 *     time.
 *
 * GUARDED on LIBTRACER_MESH_CTRL (the same env the mesh-testbed job sets); plain
 * `npm test` without it SKIPS.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { WebSocket } from 'ws';
import { TransportWs } from '@avatarsd-llc/libtracer-ws';
import { LibtracerClient, walkTopology, routeKey } from '../dist/index.js';

/** @brief `name=host:port,…` → `{name: {host, port}}`. */
function parseEndpoints(spec) {
  const out = {};
  for (const entry of (spec ?? '').split(',').filter(Boolean)) {
    const [name, hostport] = entry.split('=');
    const idx = hostport.lastIndexOf(':');
    out[name] = { host: hostport.slice(0, idx), port: Number(hostport.slice(idx + 1)) };
  }
  return out;
}

const CTRL = parseEndpoints(process.env.LIBTRACER_MESH_CTRL);
const skip = !CTRL.a ? 'set LIBTRACER_MESH_CTRL (bring up cpp/tests/testbed/compose.yml)' : false;

const utf8 = new TextDecoder();
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

/** @brief Each read's deadline, on the test's clock: the client has none of its own. */
const DEADLINE = () => AbortSignal.timeout(20000);

async function connect(name, budgetMs = 60000) {
  const { host, port } = CTRL[name];
  const deadline = Date.now() + budgetMs;
  let lastErr;
  while (Date.now() < deadline) {
    const transport = new TransportWs(`ws://${host}:${port}`, { WebSocket });
    try {
      await transport.connect();
      return {
        client: new LibtracerClient(transport, { replyEndpoint: ['driver'] }),
        transport,
      };
    } catch (err) {
      lastErr = err;
      await transport.close().catch(() => {});
      await sleep(250);
    }
  }
  throw new Error(`ctrl connect to ${name} timed out: ${lastErr}`);
}

/**
 * @brief The REAL identity resolver: read the RFC-0011 `:identity` facet (#406).
 *
 * `SETTINGS{ NAME "kind" VALUE u8, NAME "key" VALUE <32 bytes> }`. The key bytes are the
 * cross-path dedup key ADR-0044 pt 3 left to the client — this is the whole point of the
 * facet. A keyless node returns `SCHEMA_NOT_FOUND`, which surfaces here as `null` and
 * leaves that node route-distinct and the graph non-authoritative.
 *
 * Note it is served PRE-AUTH (RFC-0011 §C.2), so a walker needs no credentials to build
 * the map — which is exactly what a setup edge meeting a network for the first time has.
 */
async function identifyByFacet(client, route) {
  let record;
  try {
    // ANY registered vertex answers — the record is the NODE's (RFC-0011 §C.1), which is
    // exactly why a walker that has just crossed a link can identify where it landed
    // without first discovering the peer's root. /node/name exists on every mesh node.
    record = await client.readField([...route, 'node', 'name'], ':identity', { signal: AbortSignal.timeout(20000) });
  } catch {
    return null; // keyless node (SCHEMA_NOT_FOUND) or unreachable
  }
  // Positional members, in the fixed order §B pins: kind/<u8>, key/<bytes>.
  const kids = record.children ?? [];
  if (kids.length < 4) return null;
  const kind = kids[1].payload?.[0];
  const key = kids[3].payload;
  if (kind === undefined || !key) return null;
  return `k${kind}:${Buffer.from(key).toString('hex')}`;
}

/** @brief The driver's own ctrl link — never walk back out of the node we came in on. */
const skipCtrl = (name) => name === 'ctrl';

/** @brief The identity each compose/local node is started with — its --identity key. */
const A = 'k1:' + 'a1'.repeat(32);
const B = 'k1:' + 'b2'.repeat(32);
const C = 'k1:' + 'c3'.repeat(32);
const BUS = 'k1:' + '40'.repeat(32);

test('topology: WITHOUT identity the cyclic mesh cannot terminate — maxDepth is the only bound', { skip }, async (t) => {
  const { client, transport } = await connect('a');
  t.after(() => transport.close().catch(() => {}));

  const shallow = await walkTopology(client, { maxDepth: 3, skipLink: skipCtrl, signal: DEADLINE });
  const deep = await walkTopology(client, { maxDepth: 6, skipLink: skipCtrl, signal: DEADLINE });

  assert.equal(shallow.authoritative, false, 'no identity => the graph is a shape, not a map');
  assert.equal(shallow.truncated, true, 'the ring cannot close, so the walk truncates');
  assert.ok(
    shallow.warnings.some((w) => w.includes('#406')),
    'the result names WHY it could not terminate',
  );
  for (const n of shallow.nodes) {
    assert.equal(n.identity, null);
    assert.equal(n.routes.length, 1, 'pre-identity every node is exactly one route — nothing collapses');
  }

  // The load-bearing assertion: deepening the walk finds MORE nodes, because the same
  // three devices keep reappearing under longer routes. A terminating walk would return
  // the same node set at any sufficient depth.
  assert.ok(
    deep.nodes.length > shallow.nodes.length,
    `node count must grow with depth while devices repeat (3 hops: ${shallow.nodes.length}, 6 hops: ${deep.nodes.length})`,
  );

  // And concretely: node `a` — the vantage — is reached again one orbit later and is NOT
  // recognized as itself. ADR-0044 pt 2, made visible.
  const ids = deep.nodes.map((n) => n.id);
  assert.ok(ids.includes('/'), 'the vantage is the root node');
  // Mount paths (ADR-0061): out through a's DIAL to b (ws-client), back through b's
  // accepted LISTENER for a (ws-server) — the same orbit, spelled by vertex path.
  const orbit = '/net/ws-client/b/net/ws-server/a';
  assert.ok(ids.includes(orbit), `the vantage is ALSO reached as ${orbit} — as a separate node`);
  assert.ok(ids.includes(orbit + orbit), `and again as ${orbit + orbit} — the same device, four nodes deep`);
  t.diagnostic(`pre-identity: ${deep.nodes.length} nodes for 4 real devices — the cycle is unrolled, not closed`);
});

test('topology: WITH identity the cycle closes, nodes collapse, and the walk self-terminates', { skip }, async (t) => {
  const { client, transport } = await connect('a');
  t.after(() => transport.close().catch(() => {}));

  // maxDepth well past the ring's circumference: a terminating walk stops on its own.
  const g = await walkTopology(client, {
    signal: DEADLINE,
    maxDepth: 12,
    identify: identifyByFacet,
    skipLink: skipCtrl,
  });

  assert.equal(g.authoritative, true, 'every node identified => the graph is a real map');
  assert.equal(g.truncated, false, 'identity closed the ring, so the walk ended on its own');
  // #676 — the second honesty flag, on a REAL network: a healthy mesh drops nothing, so
  // `complete` holds and `gaps` is empty. (The failure paths are unit-tested against a
  // stub in topology-completeness.test.mjs — a healthy testbed cannot exercise them.)
  assert.equal(g.complete, true, 'every intended read landed');
  assert.deepEqual(g.gaps, [], 'nothing was dropped, so nothing is itemized');

  // Exactly the four devices the compose stack runs — no matter how many routes reach them.
  const ids = g.nodes.map((n) => n.id).sort();
  assert.deepEqual(ids, [A, B, C, BUS].sort());
  assert.equal(g.root, A, 'the vantage is node a — identified by its KEY, not a name');

  // The collapse itself: the vantage is reached again from BOTH its ring neighbours,
  // and the walk PROVED all three routes are one device. Pre-identity these were three
  // unrelated nodes (see the previous test).
  const a = g.nodes.find((n) => n.id === A);
  // Routes are MOUNT paths now (RFC-0014 §1 / ADR-0061): each hop is `net/<module>/<name>`,
  // and the module says which END of the link this node holds — a's link to b is a's DIAL
  // (ws-client) while b's link back to a is b's accepted LISTENER (ws-server). That
  // asymmetry was invisible under bare-name routing and is exactly what per-module scoping
  // makes addressable.
  assert.deepEqual(a.routes.map(routeKey).sort(), [
    '/',
    '/net/ws-client/b/net/ws-server/a',
    '/net/ws-server/c/net/ws-client/a',
  ]);

  // Every link is seen from BOTH ends, because a link is bidirectional even though the
  // DIAL that created it was not: `a` dialing `b` creates link "b" at a AND link "a" at
  // b, and either end routes through its own name. So the 5 dials surface as 8 walkable
  // edges — the bus's two inbound links are the exception: they land on its single
  // peer_named `mesh` bus, which is not descendable (next test).
  const wire = g.edges.map((e) => `${e.from} -${e.name}-> ${e.to}`).sort();
  assert.deepEqual(wire, [
    `${A} -b-> ${B}`,
    `${A} -c-> ${C}`,
    `${A} -bus-> ${BUS}`,
    `${B} -a-> ${A}`,
    `${B} -c-> ${C}`,
    `${B} -bus-> ${BUS}`,
    `${C} -a-> ${A}`,
    `${C} -b-> ${B}`,
  ].sort());
  t.diagnostic('with identity: 4 nodes, 8 edges, ring closed, walk self-terminated — the ADR-0044 pt-3 projection');
});

test('topology: bus is reached by two independent routes and collapses to one node', { skip }, async (t) => {
  const { client, transport } = await connect('a');
  t.after(() => transport.close().catch(() => {}));

  const g = await walkTopology(client, { maxDepth: 12, identify: identifyByFacet, skipLink: skipCtrl, signal: DEADLINE });
  const busNode = g.nodes.find((n) => n.id === BUS);
  const routes = busNode.routes.map(routeKey).sort();

  // a->bus directly, and a->b->bus. Two paths, one device: the dedup ADR-0044 says the
  // core will never do and the client must.
  assert.deepEqual(routes, [
    '/net/ws-client/b/net/ws-client/bus',
    '/net/ws-client/bus',
  ]);
  assert.equal(g.edges.filter((e) => e.to === BUS).length, 2, 'two distinct edges reach the one bus');
});

test('topology: a BUS link is reported with its peers, never descended', { skip }, async (t) => {
  const { client, transport } = await connect('a');
  t.after(() => transport.close().catch(() => {}));

  const g = await walkTopology(client, { maxDepth: 12, identify: identifyByFacet, skipLink: skipCtrl, signal: DEADLINE });

  // The bus's `mesh` listener is peer_named: ONE connection serving both a and b.
  const bus = g.busLinks.find((b) => b.name === 'mesh');
  assert.ok(bus, 'the peer_named listener is reported as a bus link');
  assert.equal(bus.at, BUS);
  assert.equal(bus.peers.length, 2, 'it hears exactly its two dialers');
  for (const p of bus.peers) assert.match(p, /^p\d+~\d+$/);

  // #426 closed the finding this test used to pin: a ws bus now names peers p<slot>~<gen>,
  // a legal path segment, so ADR-0044's "each listed name doubles as a routable
  // next-hop segment" holds for EVERY bus kind (the enumerable⇒addressable invariant,
  // ADR-0073 §1). The walk's routable flag — computed from RESERVED_SEGMENT_CHARS —
  // flips to true on its own.
  assert.equal(bus.routable, true, 'ws peer names are legal path segments (#426)');

  // The walk still must not descend the bus link AS the link's own NAME — routing
  // through a bus link's NAME broadcasts to every peer, drawing N replies for one
  // request (rejecting that hop on the node side is #741).
  assert.equal(g.edges.some((e) => e.name === 'mesh'), false, 'no edge descends the bus link');
  t.diagnostic(`bus link bus/mesh: peers=${JSON.stringify(bus.peers)} routable=${bus.routable}`);
});
