// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Under bind_asynclocalstorage_snapshot_to_request, a function bound during a
// request throws when called in another. A resource created in the root frame
// holds no request's state, so its functions run anywhere.
import { AsyncLocalStorage, AsyncResource } from 'node:async_hooks';
import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
import { bindToRequest } from 'which-impl';

const als = new AsyncLocalStorage();
const kErr =
  'Cannot call this AsyncLocalStorage bound function outside of the ' +
  'request in which it was created.';

// Bound at the top level, outside any request: callable in every request.
const topLevel = {
  bind: als.run(1, () => AsyncLocalStorage.bind(() => als.getStore())),
  snapshot: als.run(1, () => AsyncLocalStorage.snapshot()),
  resource: als.run(1, () => new AsyncResource('top')),
};

let captured;

// Called by the default export's fetch handler.
export function captureInRequest() {
  captured = {
    bind: als.run(2, () => AsyncLocalStorage.bind(() => als.getStore())),
    rootBind: AsyncLocalStorage.bind(() => als.getStore()),
    snapshot: als.run(2, () => AsyncLocalStorage.snapshot()),
    resource: als.run(2, () => new AsyncResource('frame')),
    resourceBound: als.run(2, () => AsyncResource.bind(() => als.getStore())),
  };
  return callAll(captured);
}

export function callCaptured() {
  return callAll(captured);
}

// Results go through JSON, which has no undefined.
function attempt(fn) {
  try {
    return fn() ?? 'undefined';
  } catch (e) {
    return `${e.name}: ${e.message}`;
  }
}

function callAll(fns) {
  return {
    bind: attempt(fns.bind),
    rootBind: attempt(fns.rootBind ?? (() => 'none')),
    snapshot: attempt(() => fns.snapshot(() => als.getStore())),
    resource: attempt(() => fns.resource.runInAsyncScope(() => als.getStore())),
    resourceBound: attempt(fns.resourceBound ?? (() => 'none')),
    topLevel: [
      attempt(topLevel.bind),
      attempt(() => topLevel.snapshot(() => als.getStore())),
      attempt(() => topLevel.resource.runInAsyncScope(() => als.getStore())),
    ],
  };
}

export const requestBinding = {
  async test() {
    const first = await (await env.SELF.fetch('http://als/capture')).json();
    deepStrictEqual(first, {
      bind: 2,
      rootBind: 'undefined',
      snapshot: 2,
      resource: 2,
      resourceBound: 2,
      topLevel: [1, 1, 1],
    });
    const err = `Error: ${kErr}`;
    const second = await (await env.SELF.fetch('http://als/call')).json();
    deepStrictEqual(second, {
      bind: bindToRequest ? err : 2,
      rootBind: bindToRequest ? err : 'undefined',
      snapshot: bindToRequest ? err : 2,
      resource: bindToRequest ? err : 2,
      resourceBound: bindToRequest ? err : 2,
      topLevel: [1, 1, 1],
    });
  },
};
