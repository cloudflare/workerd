// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve` of a directory's wrangler.jsonc, for the tests of
// wrangler.json fields, or of another config in it.

import { spawn } from 'node:child_process';
import { on } from 'node:events';
import { join, resolve } from 'node:path';
import { env } from 'node:process';

const CONTROL_FD = 3;

// Pass null for `config` to run `workerd serve` from `dir` without a path.
// Runs workerd on `config` in `dir`, with `vars` added to its environment,
// until it listens or until it exits. Answers {port, stop, stderr, relisten, waitForStderr},
// whose stderr() is complete once stop() resolves and whose relisten()
// resolves to the port of the next listen, after a --watch reload; or
// {code, stderr}.
export function serve(dir, args, vars = {}, config = 'wrangler.jsonc') {
  const childEnv = Object.fromEntries(
    Object.entries({ ...env, ...vars }).filter(([, v]) => v !== undefined)
  );
  const child = spawn(
    resolve(env.WORKERD_BINARY),
    [
      'serve',
      ...(config === null ? [] : [join(dir, config)]),
      `--control-fd=${CONTROL_FD}`,
      '--socket-addr=http=127.0.0.1:0',
      ...args,
    ],
    {
      cwd: config === null ? dir : undefined,
      stdio: ['ignore', 'inherit', 'pipe', 'pipe'],
      env: childEnv,
    }
  );
  let stderr = '';
  child.stderr.on('data', (d) => {
    stderr += d;
    process.stderr.write(d);
  });
  const waitForStderr = async (text) => {
    if (stderr.includes(text)) return;
    for await (const _ of on(child.stderr, 'data', { close: ['end'] })) {
      if (stderr.includes(text)) return;
    }
    throw new Error(`workerd exited before printing ${text}: ${stderr}`);
  };
  const exited = new Promise((resolve) => child.once('close', resolve));
  const stop = () => (child.kill(), exited);
  let relistened = () => {};
  const relisten = () => new Promise((r) => (relistened = r));
  return new Promise((resolve, reject) => {
    let buffer = '';
    child.stdio[CONTROL_FD].on('data', (d) => {
      buffer += d;
      for (const line of buffer.split('\n').slice(0, -1)) {
        const m = JSON.parse(line);
        if (m.event === 'listen') {
          relistened(m.port);
          resolve({
            port: m.port,
            stop,
            stderr: () => stderr,
            relisten,
            waitForStderr,
          });
        }
      }
      buffer = buffer.slice(buffer.lastIndexOf('\n') + 1);
    });
    child.once('error', reject);
    exited.then((code) => resolve({ code, stderr }));
  });
}
