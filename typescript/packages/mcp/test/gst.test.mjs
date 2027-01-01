// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief Launched GStreamer pipelines checked by GStreamer's own parser (#3691): each refusal
 * the ticket names, by name and before anything starts, and a checked pipeline that runs with
 * its stdout on an in-bridge. GUARDED on LIBTRACER_TEST_GST=1 (ws-interop.yml installs
 * GStreamer and sets it); with it set, a missing gst-launch-1.0 fails instead of skipping.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { symlinkSync } from 'node:fs';
import { homedir } from 'node:os';
import { join } from 'node:path';
import { harness, policy, tempDir, until } from './stream-harness.mjs';

const GST = '/usr/bin/gst-launch-1.0';
const on = process.env.LIBTRACER_TEST_GST === '1';

/** @brief A server that may launch gst-launch-1.0, with file and network elements allowed so their property checks are what refuses. */
function gstServer() {
  const wd = tempDir('lt-wd');
  const outside = tempDir('lt-outside');
  symlinkSync(outside, join(wd, 'link'));
  const stream = policy(
    {
      workdir: wd,
      programs: [{ path: GST }],
      allowedEndpoints: ['192.0.2.0/24'],
      gst: { sources: ['videotestsrc', 'filesrc', 'souphttpsrc'], sinks: ['fakesink', 'filesink', 'udpsink'] },
    },
    { remote: true, launch: true },
  );
  return { wd, ...harness({ stream }) };
}

const pipe = (s) => s.split(' ');

test('pipeline refusals through GStreamer\'s own parser: each by name, before any process starts', { skip: on ? false : 'set LIBTRACER_TEST_GST=1 where GStreamer is installed' }, async () => {
  const { call, server } = gstServer();
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const stdout = { connection: 'a', path: '/frames' };
  const cases = [
    [`-q filesrc location=${homedir()}/.ssh/id_rsa ! fdsink`, /filesrc location: .* outside the workdir/, 'filesrc in $HOME'],
    ['-q videotestsrc ! filesink location=../escape.bin', /filesink location: "\.\.\/escape\.bin" resolves to .* outside the workdir/, 'filesink escaping by ..'],
    ['-q videotestsrc ! filesink location=link/out.bin', /filesink location: "link\/out\.bin" resolves to .* outside the workdir/, 'filesink escaping by a symlink'],
    ['-q videotestsrc ! udpsink host=198.51.100.9 port=5000', /udpsink host: host "198\.51\.100\.9" port 5000 is not in allowedEndpoints/, 'udpsink to a host not on the list'],
    ['-q videotestsrc ! identity ! fdsink', /element identity is not on the element allowlist/, 'an element not on the list'],
    ['-q souphttpsrc location=http://198.51.100.9/feed ! fdsink', /souphttpsrc location: host "198\.51\.100\.9" port 80 is not in allowedEndpoints/, 'souphttpsrc to a host not on the list'],
    ['-q videotestsrc ! nosuchelement ! fdsink', /the pipeline does not parse/, 'an element GStreamer does not know'],
    ['-q videotestsrc ! fakesink', /starts or ends at a bridge/, 'no bridge end'],
  ];
  for (const [p, re, what] of cases) {
    const r = await call('run_open', { program: 'gst-launch-1.0', args: pipe(p), stdout });
    assert.equal(r.isError, true, `${what}: not refused: ${JSON.stringify(r.body)}`);
    assert.equal(r.body.error.source, 'server', what);
    assert.match(r.body.error.message, re, what);
  }
  const log = (await call('run_status')).body.log;
  assert.deepEqual(log.map((e) => e.event), cases.map(() => 'refused'), 'nothing started');
  await server.close();
});

test('a checked pipeline runs with its stdout on an in-bridge: N frames arrive as N values', { skip: on ? false : 'set LIBTRACER_TEST_GST=1 where GStreamer is installed' }, async () => {
  const { call, server } = gstServer();
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const sub = await call('subscribe', { connection: 'a', path: '/frames' });
  const r = await call('run_open', {
    program: 'gst-launch-1.0',
    args: pipe('-q videotestsrc num-buffers=5 ! video/x-raw,format=GRAY8,width=16,height=8 ! fdsink'),
    stdout: { connection: 'a', path: '/frames', framing: 'raw', frameBytes: 128 },
  });
  assert.equal(r.isError, false, JSON.stringify(r.body));
  const st = await until(async () => {
    const s = (await call('run_status', { run: r.body.run })).body;
    return !s.running && s;
  }, 20000, 'gst-launch-1.0 to exit');
  assert.equal(st.exit.code, 0, JSON.stringify(st));
  await until(async () => (await call('bridge_stats', { bridge: r.body.bridges.stdout })).body.messages === 5, 5000, '5 values');
  const got = (await call('collect', { connection: 'a', subscription: sub.body.subscription })).body.values;
  assert.equal(got.length, 5);
  assert.ok(got.every((v) => v.value.hex.length === 256));
  await server.close();
});
