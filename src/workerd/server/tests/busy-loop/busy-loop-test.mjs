// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
//
// `workerd serve` of a request that awaits a Durable Object in the same process in a loop. That
// loop never lets the event loop's queue drain, and so never lets it sleep: its timers are to
// fire, and its sockets to be served, regardless.

import assert from 'node:assert/strict';
import { env } from 'node:process';
import { after, before, test } from 'node:test';
import { WorkerdServerHarness } from '../server-harness.mjs';

const workerd = new WorkerdServerHarness({
  workerdBinary: env.WORKERD_BINARY,
  workerdConfig: env.WORKERD_CONFIG,
  listenPortNames: ['http'],
});
let http;
let inspector;

before(async () => {
  await workerd.start();
  http = `http://127.0.0.1:${await workerd.getListenPort('http')}`;
  inspector = `http://127.0.0.1:${await workerd.getListenInspectorPort()}`;
});
after(() => workerd.stop());

// A starved server fails the request rather than hangs the test.
function get(url) {
  return fetch(url, { signal: AbortSignal.timeout(5_000) });
}

async function getJson(url) {
  const response = await get(url);
  assert.equal(response.status, 200);
  return await response.json();
}

test('a setTimeout() fires while a request awaits a Durable Object in a loop', async () => {
  const { reads } = await getJson(`${http}/until-timer`);
  assert.ok(reads > 0, `reads: ${reads}`);
});

test('the server answers while a request awaits a Durable Object in a loop', async () => {
  // The loop runs until the server serves a `/ready` that comes after it started.
  const looping = getJson(`${http}/until-ready`);
  // Observed now, so that a failure of the polls below does not leave it unhandled.
  looping.catch(() => {});

  // New connections, while the loop reads: the worker's, and the inspector's.
  const deadline = Date.now() + 5_000;
  while ((await getJson(`${http}/reads`)).reads === 0) {
    assert.ok(Date.now() < deadline, 'the loop did not start');
  }
  await getJson(`${inspector}/json/version`);
  const { reads: sofar } = await getJson(`${http}/reads`);
  assert.ok(sofar > 0, `reads: ${sofar}`);

  assert.equal(await (await get(`${http}/ready`)).text(), 'ok');
  const { reads } = await looping;
  assert.ok(reads >= sofar, `reads: ${reads}, so far: ${sofar}`);
});
