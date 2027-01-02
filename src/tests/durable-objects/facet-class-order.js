// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Which class a facet's `class` option names when the binding passed is one
// kind of loopback namespace and has the other kind on its prototype chain.
// A binding is recognized through its prototype chain, so the kinds are
// tried in a fixed order: a loopback Durable Object namespace (a class with
// storage) before a loopback colo-local namespace (an ephemeral class).

import assert from 'node:assert';
import { DurableObject } from 'cloudflare:workers';

export class Counter extends DurableObject {
  className() {
    return 'Counter';
  }

  // Starts the facet `name` with `class: ctx.exports[binding]`, while that
  // binding inherits from `ctx.exports[prototype]` if `prototype` is given,
  // and returns the class it started.
  async facetClass(name, binding, prototype) {
    const exports = this.ctx.exports;
    const saved = Object.getPrototypeOf(exports[binding]);
    if (prototype !== undefined) {
      Object.setPrototypeOf(exports[binding], exports[prototype]);
    }
    try {
      const facet = this.ctx.facets.get(name, () => ({
        class: exports[binding],
      }));
      return await facet.className();
    } catch (e) {
      return `${e.name}: ${e.message}`;
    } finally {
      Object.setPrototypeOf(exports[binding], saved);
    }
  }
}

export class Eph extends DurableObject {
  className() {
    return 'Eph';
  }
}

export const loopbackNamespaceBeforeColoLocal = {
  async test(controller, env) {
    const stub = env.NS.getByName('facet-class-order');
    assert.deepStrictEqual(
      {
        'colo-local loopback': await stub.facetClass('eph', 'Eph'),
        'loopback namespace inheriting the colo-local one':
          await stub.facetClass('counter-on-eph', 'Counter', 'Eph'),
        'colo-local loopback inheriting the loopback namespace':
          await stub.facetClass('eph-on-counter', 'Eph', 'Counter'),
      },
      {
        'colo-local loopback': 'Eph',
        'loopback namespace inheriting the colo-local one': 'Counter',
        'colo-local loopback inheriting the loopback namespace': 'Counter',
      }
    );
  },
};
