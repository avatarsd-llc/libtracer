// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The sandbox (#3691): under bubblewrap a launched process reads its working folder and
 * nothing of $HOME or the host's /tmp, opens no socket to the host, and a grandchild that
 * escapes to a session of its own still dies with the run. GUARDED on LIBTRACER_TEST_SANDBOX=1
 * (ws-interop.yml's `bridge-sandbox` job, on a runner where bwrap works); the policy there
 * REQUIRES the sandbox, so a bwrap that does not work fails the tests instead of skipping them.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { copyFileSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { createServer } from 'node:net';
import { homedir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { finished, harness, policy, tempDir, until } from './stream-harness.mjs';

const on = process.env.LIBTRACER_TEST_SANDBOX === '1';
const skip = on ? false : 'set LIBTRACER_TEST_SANDBOX=1 where bwrap works';
const EMIT = fileURLToPath(new URL('./fixtures/emit.mjs', import.meta.url));

/** @brief A server that launches cat and node under a required sandbox; emit.mjs is copied into the workdir, the only place the sandbox shows. */
function sandboxed(caps = {}) {
  const wd = tempDir('lt-wd');
  copyFileSync(EMIT, join(wd, 'emit.mjs'));
  const stream = policy({ workdir: wd, programs: [{ path: '/usr/bin/cat' }, { path: process.execPath }], sandbox: 'require' }, { launch: true });
  return { wd, emit: join(wd, 'emit.mjs'), ...harness({ stream, caps }) };
}

test('under the sandbox a launched process cannot read a file outside the working folder', { skip }, async () => {
  const { wd, call, server } = sandboxed();
  writeFileSync(join(wd, 'inside.txt'), 'inside\n');
  const inHome = join(homedir(), `lt-sandbox-secret-${process.pid}`);
  writeFileSync(inHome, 'secret\n');
  const inTmp = join(tempDir('lt-outside'), 'secret.txt');
  writeFileSync(inTmp, 'secret\n');
  const cat = async (file) => {
    const r = await call('run_open', { program: 'cat', args: [file] });
    assert.equal(r.isError, false, JSON.stringify(r.body));
    assert.equal(r.body.sandbox, 'bwrap');
    return finished(call, r.body.run);
  };
  try {
    const ok = await cat(join(wd, 'inside.txt'));
    assert.deepEqual([ok.exit.code, ok.stdout.tail], [0, 'inside\n'], 'the working folder is readable');
    for (const f of [inHome, inTmp, '/root/.bashrc']) {
      const s = await cat(f);
      assert.notEqual(s.exit.code, 0, `${f} was readable: ${JSON.stringify(s)}`);
      assert.equal(s.stdout.tail, '', f);
      assert.match(s.stderr.tail, /No such file|Permission denied/, f);
    }
  } finally {
    rmSync(inHome, { force: true });
    await server.close();
  }
});

test('under the sandbox a launched process opens no socket to the host, even to loopback', { skip }, async () => {
  const { emit, call, server } = sandboxed();
  let accepted = 0;
  const listener = createServer((s) => {
    accepted++;
    s.destroy();
  });
  await new Promise((r) => listener.listen(0, '127.0.0.1', r));
  try {
    const r = await call('run_open', { program: 'node', args: [emit, 'connect', String(listener.address().port)] });
    assert.equal(r.isError, false, JSON.stringify(r.body));
    const s = await finished(call, r.body.run);
    assert.notEqual(s.stdout.tail.trim(), 'connected', JSON.stringify(s));
    assert.equal(accepted, 0, 'the host listener saw no connection');
  } finally {
    listener.close();
    await server.close();
  }
});

test('under the sandbox a grandchild that escapes to its own session dies with the run', { skip }, async () => {
  const { wd, emit, call, server } = sandboxed({ maxLaunches: 1 });
  try {
    const r = await call('run_open', { program: 'node', args: [emit, 'escape'] });
    assert.equal(r.isError, false, JSON.stringify(r.body));
    assert.equal(r.body.sandbox, 'bwrap');
    await until(() => {
      try {
        return readFileSync(join(wd, 'beat'), 'utf8') !== '';
      } catch {
        return false;
      }
    }, 10000, 'the grandchild heartbeat');
    const st = (await call('run_stop', { run: r.body.run })).body;
    assert.equal(st.running, false);
    await new Promise((res) => setTimeout(res, 500));
    const before = readFileSync(join(wd, 'beat'), 'utf8');
    await new Promise((res) => setTimeout(res, 700));
    assert.equal(readFileSync(join(wd, 'beat'), 'utf8'), before, 'the heartbeat stopped: the grandchild is gone');
    assert.equal((await call('run_open', { program: 'cat', args: ['/dev/null'] })).isError, false, 'the slot is free');
  } finally {
    await server.close();
  }
});
