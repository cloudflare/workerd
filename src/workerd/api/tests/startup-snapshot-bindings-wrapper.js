// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The wrapper module of the wrapped bindings in startup-snapshot-bindings-test. Each export is
// the entrypoint of one kind of binding: it receives the inner bindings and returns the object
// the Worker sees in `env`.

import entrypoints from 'cloudflare-internal:workers';
import wrappedBinding from 'cloudflare-internal:wrapped-binding';

// How many Doors this module instance has built. A Worker started from a startup snapshot has
// the Door its zygote built, so the count it sees is still 1.
let doorsBuilt = 0;

// Shaped like the wrapped bindings workerd ships (cloudflare-internal:d1-api, hyperdrive): a
// JavaScript subclass of the native WrappedBinding with private fields, accessors and a method
// defined on the instance, and a reference to itself.
class Door extends wrappedBinding.WrappedBinding {
  #fetcher;
  #label = 'door';

  constructor(env) {
    super(env.fetcher);
    this.#fetcher = env.fetcher;
    this.self = this;
    doorsBuilt++;
    Object.defineProperties(this, {
      label: { enumerable: true, get: () => this.#label },
      doorsBuilt: { enumerable: true, get: () => doorsBuilt },
      ping: { value: () => this.#fetcher.ping() },
    });
  }
}

export default function makeDoor(env) {
  return new Door(env);
}

// A plain object over inner bindings that are not capabilities.
export function plain(env) {
  return { label: () => env.label, key: env.key };
}

// Holds an object no snapshot carries: a decoder with the first byte of a two-byte character
// pending.
export function unclonable() {
  const decoder = new TextDecoder();
  decoder.decode(new Uint8Array([0xc3]), { stream: true });
  return { decoder };
}

// Maps a virtual host to the inner fetcher and keeps only its address, so that nothing the
// binding holds leads to the fetcher.
export function virtualHost(env) {
  return { authority: entrypoints.mapVirtualHost(env.fetcher, 5432) };
}
