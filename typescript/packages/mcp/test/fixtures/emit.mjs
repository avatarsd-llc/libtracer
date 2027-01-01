// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright 2026 avatarsd LLC

/**
 * @brief A program the stream tests launch through `run_open`. Modes:
 * - `flood <bytes>`: that many bytes on stdout and on stderr, then exit.
 * - `frames <n> <size>`: n length-prefixed frames of size bytes (frame i filled with i) on stdout.
 * - `grandchild`: start a grandchild in the same process group, print its pid, then wait forever.
 * - `count <n>`: read length-prefixed frames from stdin; after n, print n and exit.
 * - `escape`: start a grandchild in a session of its own that keeps stdout open and writes the
 *   time to `beat` in the cwd every 100 ms; print its pid, then wait forever.
 * - `connect <port>`: try a TCP connection to 127.0.0.1:<port>; print `connected` or the error code.
 * - `touch <folder>`: try to create, rename and remove in that folder; print each outcome.
 * - `unix <path> <n>`: connect to a unix socket, read n length-prefixed frames, print `got <n>`.
 */

import { spawn } from 'node:child_process';
import { connect } from 'node:net';

const [mode, a, b] = process.argv.slice(2);
if (mode === 'flood') {
  process.stdout.write(Buffer.alloc(Number(a), 'o'));
  process.stderr.write(Buffer.alloc(Number(a), 'e'));
} else if (mode === 'frames') {
  for (let i = 0; i < Number(a); i++) {
    const h = Buffer.alloc(4);
    h.writeUInt32LE(Number(b), 0);
    process.stdout.write(Buffer.concat([h, Buffer.alloc(Number(b), i)]));
  }
} else if (mode === 'grandchild') {
  const g = spawn(process.execPath, ['-e', 'setInterval(() => {}, 1000)'], { stdio: 'ignore' });
  process.stdout.write(`${g.pid}\n`);
  setInterval(() => {}, 1000);
} else if (mode === 'escape') {
  const beat = "setInterval(() => require('fs').writeFileSync('beat', String(Date.now())), 100)";
  const g = spawn(process.execPath, ['-e', beat], { detached: true, stdio: ['ignore', 'inherit', 'ignore'] });
  process.stdout.write(`${g.pid}\n`);
  setInterval(() => {}, 1000);
} else if (mode === 'connect') {
  const s = connect(Number(a), '127.0.0.1');
  s.on('connect', () => {
    process.stdout.write('connected\n');
    process.exit(0);
  });
  s.on('error', (err) => {
    process.stdout.write(`${err.code}\n`);
    process.exit(1);
  });
} else if (mode === 'touch') {
  const fs = await import('node:fs');
  const tries = {
    create: () => fs.writeFileSync(`${a}/planted`, 'x'),
    rename: () => fs.renameSync(`${a}/s.sock`, `${a}/moved.sock`),
    remove: () => fs.unlinkSync(`${a}/s.sock`),
    mkdir: () => fs.mkdirSync(`${a}/sub`),
  };
  for (const [what, fn] of Object.entries(tries)) {
    try {
      fn();
      process.stdout.write(`${what} ok\n`);
    } catch (err) {
      process.stdout.write(`${what} ${err.code}\n`);
    }
  }
} else if (mode === 'unix') {
  let buf = Buffer.alloc(0);
  let n = 0;
  const s = connect(a);
  s.on('data', (c) => {
    buf = Buffer.concat([buf, c]);
    while (buf.length >= 4 && buf.length >= 4 + buf.readUInt32LE(0)) {
      buf = buf.subarray(4 + buf.readUInt32LE(0));
      if (++n === Number(b)) {
        process.stdout.write(`got ${n}\n`);
        process.exit(0);
      }
    }
  });
  s.on('error', (err) => {
    process.stdout.write(`${err.code}\n`);
    process.exit(1);
  });
} else if (mode === 'count') {
  let buf = Buffer.alloc(0);
  let n = 0;
  process.stdin.on('data', (c) => {
    buf = Buffer.concat([buf, c]);
    while (buf.length >= 4 && buf.length >= 4 + buf.readUInt32LE(0)) {
      buf = buf.subarray(4 + buf.readUInt32LE(0));
      if (++n === Number(a)) {
        process.stdout.write(`${n}\n`);
        process.exit(0);
      }
    }
  });
}
