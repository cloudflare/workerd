// Copyright (c) 2024 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
import { env } from 'node:process';
import { beforeEach, afterEach } from 'node:test';
import assert from 'node:assert';
import CDP from 'chrome-remote-interface';
import { WorkerdServerHarness } from '../server-harness.mjs';

export let workerd;

assert(
  env.WORKERD_BINARY !== undefined,
  'You must set the WORKERD_BINARY environment variable.'
);
assert(
  env.WORKERD_CONFIG !== undefined,
  'You must set the WORKERD_CONFIG environment variable.'
);

beforeEach(async () => {
  workerd = new WorkerdServerHarness({
    workerdBinary: env.WORKERD_BINARY,
    workerdConfig: env.WORKERD_CONFIG,

    // Socket names expected in the `workerdConfig` file: `WORKERD_LISTEN_PORTS`, comma-separated,
    // or `http` alone.
    listenPortNames: env.WORKERD_LISTEN_PORTS?.split(',') ?? ['http'],

    // The config's Worker Loader binding needs the "experimental" compat flag.
    extraArgs: ['--experimental'],
  });

  await workerd.start();

  // We wait for the worker's HTTP port to come online before starting the test case. If we don't,
  // and the inspector port comes online first, there's a chance the inspector connection will fail
  // with 404 because the isolate doesn't exist yet.
  await workerd.getListenPort('http');
});

afterEach(async () => {
  // A test that called stopWorkerd() has stopped it already.
  if (workerd === null) return;
  const [code, signal] = await workerd.stop();
  assert(code === 0 || signal === 'SIGTERM');
  workerd = null;
});

// Stops workerd with SIGTERM within the test, and returns its exit [code, signal].
export async function stopWorkerd() {
  const result = await workerd.stop();
  workerd = null;
  return result;
}

// `target` defaults to a service name expected in the `workerdConfig` file.
export async function connectInspector(port, target = '/main') {
  return await CDP({
    port,
    target,

    // Required to avoid trying to load the Protocol (schema, I guess?) from workerd, which doesn't
    // implement the inspector protocol message in question.
    local: true,
  });
}
