// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief The sandbox (#3691): under bubblewrap a launched process reads its working folder and
 * nothing of $HOME or the host's /tmp. GUARDED on LIBTRACER_TEST_SANDBOX=1 (ws-interop.yml's
 * `bridge-sandbox` job, on a runner where bwrap works); the policy there REQUIRES the sandbox,
 * so a bwrap that does not work fails the test instead of skipping it.
 */

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { rmSync, writeFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { join } from 'node:path';
import { harness, policy, tempDir, until } from './stream-harness.mjs';

const on = process.env.LIBTRACER_TEST_SANDBOX === '1';

test('under the sandbox a launched process cannot read a file outside the working folder', { skip: on ? false : 'set LIBTRACER_TEST_SANDBOX=1 where bwrap works' }, async () => {
  const wd = tempDir('lt-wd');
  writeFileSync(join(wd, 'inside.txt'), 'inside\n');
  const inHome = join(homedir(), `lt-sandbox-secret-${process.pid}`);
  writeFileSync(inHome, 'secret\n');
  const inTmp = join(tempDir('lt-outside'), 'secret.txt');
  writeFileSync(inTmp, 'secret\n');
  const { call, server } = harness({ stream: policy({ workdir: wd, programs: [{ path: '/usr/bin/cat' }], sandbox: 'require' }, { launch: true }) });
  const cat = async (file) => {
    const r = await call('run_open', { program: 'cat', args: [file] });
    assert.equal(r.isError, false, JSON.stringify(r.body));
    assert.equal(r.body.sandbox, 'bwrap');
    return until(async () => {
      const s = (await call('run_status', { run: r.body.run })).body;
      return !s.running && s;
    }, 10000, `cat ${file}`);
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
