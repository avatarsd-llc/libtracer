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
import { execFileSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';
import { ALWAYS_BUILT, DEFAULT_CAPS, DEFAULT_GST_ELEMENTS, DEFAULT_GST_SINKS, DEFAULT_GST_SOURCES, Runs, checkPipeline, propertyClass } from '../dist/index.js';
import { homedir } from 'node:os';
import { join } from 'node:path';
import { harness, policy, tempDir, until, finished } from './stream-harness.mjs';

const GST = '/usr/bin/gst-launch-1.0';
const on = process.env.LIBTRACER_TEST_GST === '1';

/**
 * @brief A server that may launch gst-launch-1.0, with file elements allowed so their path checks
 * are what refuses, and network elements listed too so that their by-name refusal is what refuses.
 */
function gstServer() {
  const wd = tempDir('lt-wd');
  const outside = tempDir('lt-outside');
  symlinkSync(outside, join(wd, 'link'));
  const stream = policy(
    {
      workdir: wd,
      programs: [{ path: GST }],
      gst: { sources: ['videotestsrc', 'filesrc', 'souphttpsrc', 'udpsrc'], sinks: ['fakesink', 'filesink', 'udpsink', 'splitmuxsink'] },
    },
    { launch: true },
  );
  return { wd, ...harness({ stream }) };
}

const pipe = (s) => s.split(' ');
/** @brief The by-name network refusal of @p factory, with its bridge hint. */
const NET = (factory) => new RegExp(`^element ${factory} is a network element: a launched pipeline gets no network; put a bridge end there .* open a udp: or tcp: bridge`);

test('pipeline refusals through GStreamer\'s own parser: each by name, before any process starts', { skip: on ? false : 'set LIBTRACER_TEST_GST=1 where GStreamer is installed' }, async () => {
  const { call, server } = gstServer();
  await call('connect', { name: 'a', url: 'ws://node-a' });
  const stdout = { connection: 'a', path: '/frames' };
  const cases = [
    [`-q filesrc location=${homedir()}/.ssh/id_rsa ! fdsink`, /filesrc location: ".*" is not inside the workdir$/, 'filesrc in $HOME'],
    ['-q videotestsrc ! filesink location=../escape.bin', /^filesink location: "\.\.\/escape\.bin" is not inside the workdir$/, 'filesink escaping by ..'],
    ['-q videotestsrc ! filesink location=link/out.bin', /^filesink location: "link\/out\.bin" is not inside the workdir$/, 'filesink escaping by a symlink'],
    ['-q videotestsrc ! udpsink host=198.51.100.9 port=5000', NET('udpsink'), 'udpsink, by name'],
    ['-q udpsrc port=5004 ! fdsink', NET('udpsrc'), 'udpsrc, by name'],
    ['-q souphttpsrc location=http://198.51.100.9/feed ! fdsink', NET('souphttpsrc'), 'souphttpsrc, by name'],
    ['-q videotestsrc ! identity ! fdsink', /^element identity is not on the allowlist$/, 'an element not on the list, never built'],
    ['-q tcpserversrc port=4000 ! fdsink', NET('tcpserversrc'), 'a network element not on any list, never built'],
    ['-q videotestsrc ! nosuchelement ! fdsink', /the pipeline does not parse/, 'an element GStreamer does not know'],
    ['-q videotestsrc ! fakesink', /starts or ends at a bridge/, 'no bridge end'],
  ];
  for (const [p, re, what] of cases) {
    const r = await call('run_open', { program: 'gst-launch-1.0', args: pipe(p), stdout });
    assert.equal(r.isError, true, `${what}: not refused: ${JSON.stringify(r.body)}`);
    assert.equal(r.body.error.source, 'server', what);
    assert.match(r.body.error.message, re, what);
  }
  // The reviewer's cases: an element-valued property carrying a nested pipeline, a structure
  // property, and a sibling of an allowed element in the same plugin.
  const both = { stdin: { connection: 'a', path: '/in' }, stdout };
  const more = [
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'sink=queue ! filesink location=/tmp/lt-nested.bin'], /property sink is an unclassified object value|not on the allowlist/, 'splitmuxsink sink="queue ! filesink …"'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'sink=fdsink fd=2'], /property sink is an unclassified object value/, 'splitmuxsink sink="fdsink fd=2"'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'muxer-properties=props,location=/tmp/lt-x'], /property muxer-properties is an unclassified boxed value/, 'splitmuxsink muxer-properties as a structure'],
    [['-q', 'fdsrc', '!', 'identity', '!', 'fdsink'], /^element identity is not on the allowlist$/, 'identity, a sibling of fdsrc in coreelements'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'sink::location=/tmp/x'], /child property/, 'a child:: assignment'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'mp4mux', 'faststart=true', 'faststart_file=/tmp/lt-victim'], /property faststart-file is the element's own and refused when set/, 'faststart_file= on a default mp4mux'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'muxer_properties=props,location=/tmp/lt-x'], /property muxer-properties is an unclassified boxed value/, 'muxer_properties='],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink.(', 'muxer-properties=props,location=/tmp/lt-x', 'queue', ')'], /property muxer-properties is an unclassified boxed value/, 'splitmuxsink.(muxer-properties=…)'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', '@preset=evil'], /a preset/, '@preset='],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink@preset=evil'], /a preset/, 'a glued @preset='],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'location', '-q', '=/tmp/lt-x'], /reads as an option; options go in front/, '-q inside an assignment'],
    [['-q', 'videotestsrc', '!', 'fdsink', 'splitmuxsink', 'location', '-e', '=/tmp/lt-x'], /reads as an option/, '-e inside an assignment'],
  ];
  for (const [args, re, what] of more) {
    const r = await call('run_open', { program: 'gst-launch-1.0', args, ...both });
    assert.equal(r.isError, true, `${what}: not refused: ${JSON.stringify(r.body)}`);
    assert.match(r.body.error.message, re, what);
  }
  const log = (await call('run_status')).body.log;
  assert.deepEqual(log.map((e) => e.event), [...cases, ...more].map(() => 'refused'), 'nothing started');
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
  if (process.env.LIBTRACER_TEST_SANDBOX === '1') assert.equal(r.body.sandbox, 'bwrap', 'the sandbox leg runs the pipeline under bwrap');
  const st = await finished(call, r.body.run);
  assert.equal(st.exit.code, 0, JSON.stringify(st));
  await until(async () => (await call('bridge_stats', { bridge: r.body.bridges.stdout })).body.messages === 5, 5000, '5 values');
  const got = (await call('collect', { connection: 'a', subscription: sub.body.subscription })).body.values;
  assert.equal(got.length, 5);
  assert.ok(got.every((v) => v.value.hex.length === 256));
  await server.close();
});

test('audit: every writable string property of every element the server allows by default is classified', { skip: on ? false : 'set LIBTRACER_TEST_GST=1 where GStreamer is installed' }, () => {
  const factories = [...new Set([...DEFAULT_GST_ELEMENTS, ...DEFAULT_GST_SOURCES, ...DEFAULT_GST_SINKS, ...ALWAYS_BUILT, 'queue2', 'downloadbuffer', 'filesrc', 'filesink'])];
  const out = execFileSync('/usr/bin/python3', ['-I', fileURLToPath(new URL('./fixtures/gst-string-props.py', import.meta.url)), ...factories], { encoding: 'utf8' });
  const { props, missing } = JSON.parse(out);
  const unclassified = Object.entries(props).flatMap(([factory, names]) => names.filter((n) => propertyClass(factory, n) === null).map((n) => `${factory}.${n}`));
  console.log(`audited ${Object.keys(props).length} factories; not installed here: ${missing.join(', ') || 'none'}`);
  assert.deepEqual(unclassified, [], 'classify each in stream-policy.ts: file, refused, outward or safe');
  assert.ok(Object.keys(props).length >= 20, 'the audit reached the default elements');
});

test('audit: every default element, untouched between bridge ends, passes the check', { skip: on ? false : 'set LIBTRACER_TEST_GST=1 where GStreamer is installed' }, async () => {
  const wd = tempDir('lt-wd');
  const p = policy({ workdir: wd, programs: [{ path: GST }] }, { launch: true });
  const runs = new Runs(p, DEFAULT_CAPS, () => undefined);
  const wired = { stdin: true, stdout: true };
  const refused = [];
  const unlinkable = [];
  let passed = 0;
  const shapes = [
    ...DEFAULT_GST_ELEMENTS.map((e) => ['-q', 'fdsrc', '!', e, '!', 'fdsink']),
    ...DEFAULT_GST_SOURCES.map((e) => ['-q', e, '!', 'fdsink']),
    ...DEFAULT_GST_SINKS.map((e) => ['-q', 'fdsrc', '!', e]),
  ];
  for (const args of shapes) {
    let elements;
    try {
      elements = await runs.parseGst(args, wired);
    } catch (err) {
      // A shape GStreamer cannot build here (an element not installed, or no caps in common with
      // fdsrc) says nothing about the check; a refusal by the allowlist would.
      if (/not on the allowlist/.test(err.message)) refused.push(`${args.join(' ')}: ${err.message}`);
      else unlinkable.push(`${args.join(' ')}: ${err.message}`);
      continue;
    }
    try {
      checkPipeline(p, elements.elements, wired, elements.pipeline, elements.tmpdir);
      passed++;
    } catch (err) {
      refused.push(`${args.join(' ')}: ${err.message}`);
    }
  }
  console.log(`untouched default elements: ${passed} pass; not built here: ${unlinkable.length ? unlinkable.join('; ') : 'none'}`);
  assert.deepEqual(refused, [], 'an untouched default element must pass');
  assert.ok(passed >= 20, 'the audit reached the default elements');
});
