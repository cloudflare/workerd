// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The Durable Object classes the suite's namespaces and `ctx.exports`
// entries refer to. Counter has a namespace (NS), so `ctx.exports.Counter` is
// a loopback namespace; Child has none, so `ctx.exports.Child` is a loopback
// class. Other backs a second namespace (OTHER).

import { DurableObject } from 'cloudflare:workers';
import {
  className,
  describe,
  describeError,
  describeId,
  recorder,
  settle,
} from 'harness';

// What a Durable Object sees of itself: its class, its `ctx.props`, and its
// `ctx.id`.
function describeCtxId(object, expectedName) {
  const ctx = object.ctx;
  const self = {
    constructor: object.constructor.name,
    props: ctx.props === undefined ? '<undefined>' : ctx.props,
  };
  const id = ctx.id;
  if (typeof id === 'string') return { ...self, stringId: id };
  return {
    ...self,
    class: className(id),
    ...describeId(id),
    ownKeys: Reflect.ownKeys(id).map(String),
    sameObjectEachRead: ctx.id === id,
    equalsNamespaceId:
      expectedName === undefined
        ? '<not compared>'
        : id.equals(ctx.exports.Counter.idFromName(expectedName)),
  };
}

export class Counter extends DurableObject {
  ping() {
    return 'pong';
  }

  echo(value) {
    return value;
  }

  describeCtxId(expectedName) {
    return describeCtxId(this, expectedName);
  }

  // Starts a facet whose startup options `kind` names, and returns what the
  // facet reports of its `ctx.id`, or the error starting or calling it gave.
  async facet(kind) {
    const exports = this.ctx.exports;
    const options = {
      loopbackNamespace: () => ({ class: exports.Counter }),
      specializedNamespace: () => ({
        class: exports.Counter({ props: { a: 1 } }),
      }),
      loopbackClass: () => ({ class: exports.Child }),
      specializedClass: () => ({ class: exports.Child({ props: { a: 1 } }) }),
      withId: () => ({
        class: exports.Child,
        id: exports.Counter.idFromName('facet-id'),
      }),
      withStringId: () => ({ class: exports.Child, id: 'string-id' }),
      notAClass: () => ({ class: {} }),
      namespaceAsClass: () => ({ class: this.env.NS }),
      badId: () => ({ class: exports.Child, id: 5 }),
      stubAsId: () => ({
        class: exports.Child,
        id: this.env.NS.get(exports.Counter.idFromName('x')),
      }),
      // Look-alikes and falsy values as `id` and `class`.
      proxyId: () => ({
        class: exports.Child,
        id: new Proxy(exports.Counter.idFromName('facet-id'), {}),
      }),
      inheritedId: () => ({
        class: exports.Child,
        id: Object.create(exports.Counter.idFromName('facet-id')),
      }),
      envNamespaceId: () => ({
        class: exports.Child,
        id: this.env.NS.idFromName('facet-id'),
      }),
      nullId: () => ({ class: exports.Child, id: null }),
      emptyId: () => ({ class: exports.Child, id: '' }),
      proxyClass: () => ({ class: new Proxy(exports.Counter, {}) }),
      jurisdictionChildClass: () => ({ class: exports.Counter.jurisdiction() }),
      missingClass: () => ({}),
      nullOptions: () => null,
      // What reading the options and the ID touches.
      recordedOptions: () =>
        recorder(log, 'options', { class: exports.Child, id: 'recorded' }),
      recordedId: () => ({
        class: exports.Child,
        id: recorder(log, 'id', exports.Counter.idFromName('facet-id')),
      }),
      // The props of a specialized class, from odd option bags.
      inheritedProps: () => ({
        class: exports.Counter(Object.create({ props: { a: 1 } })),
      }),
      arrayProps: () => ({ class: exports.Counter({ props: [1, 2] }) }),
      functionProps: () => ({ class: exports.Counter({ props: () => {} }) }),
      proxyProps: () => ({
        class: exports.Counter({ props: new Proxy({ a: 1 }, {}) }),
      }),
      recordedCallOptions: () => ({
        class: exports.Counter(
          recorder(log, 'call options', { props: { a: 1 } })
        ),
      }),
    }[kind];
    const log = [];
    let result;
    try {
      const facet = this.ctx.facets.get(kind, options);
      result = { ok: await facet.describeCtxId('facet-id') };
    } catch (e) {
      result = { error: describeError(e) };
    }
    if (log.length > 0) result.log = log;
    return result;
  }

  // IDs from one namespace or context used in another, inside a Durable
  // Object: its own ctx.id through the env binding and through ctx.exports,
  // and IDs of each through the other.
  async crossIds() {
    const exports = this.ctx.exports;
    const ping = (make) => settle(() => Promise.resolve(make().ping()));
    return {
      'env get of ctx.id': await ping(() => this.env.NS.get(this.ctx.id)),
      'loopback get of ctx.id': await ping(() =>
        exports.Counter.get(this.ctx.id)
      ),
      'loopback get of an env ID': await ping(() =>
        exports.Counter.get(this.env.NS.idFromName('x'))
      ),
      'env get of a loopback ID': await ping(() =>
        this.env.NS.get(exports.Counter.idFromName('x'))
      ),
      'ctx.id equals the env ID': this.ctx.id.equals(
        this.env.NS.idFromName('cross')
      ),
      'loopback ID equals the env ID': exports.Counter.idFromName('x').equals(
        this.env.NS.idFromName('x')
      ),
    };
  }

  // What storage.put() does with the binding objects and an ID.
  async storeBindings() {
    const exports = this.ctx.exports;
    const values = {
      ID: () => this.ctx.id,
      'env namespace': () => this.env.NS,
      'loopback namespace': () => exports.Counter,
      'loopback class': () => exports.Child,
      'specialized class': () => exports.Child({ props: { a: 1 } }),
    };
    const out = {};
    for (const [label, make] of Object.entries(values)) {
      const put = await settle(() => this.ctx.storage.put(label, make()));
      out[label] =
        'resolved' in put
          ? { put, get: describe(await this.ctx.storage.get(label)) }
          : { put };
    }
    return out;
  }

  // Stores a stub from each kind of namespace in this object's storage,
  // which only a persistent stub survives: one from a `ctx.exports`
  // namespace of a worker with allow_irrevocable_stub_storage. A
  // jurisdiction() child of that namespace inherits the bit; an env binding
  // never has it.
  async storeStubs() {
    const exports = this.ctx.exports;
    const stubs = {
      'loopback getByName': () => exports.Counter.getByName('stored'),
      'loopback get': () =>
        exports.Counter.get(exports.Counter.idFromName('stored')),
      'loopback jurisdiction() child': () =>
        exports.Counter.jurisdiction().getByName('stored'),
      'loopback jurisdiction(undefined) child': () =>
        exports.Counter.jurisdiction(undefined).getByName('stored'),
      'env getByName': () => this.env.NS.getByName('stored'),
      'env jurisdiction() child': () =>
        this.env.NS.jurisdiction().getByName('stored'),
    };
    const out = {};
    for (const [label, make] of Object.entries(stubs)) {
      const put = await settle(() => this.ctx.storage.put(label, make()));
      if ('resolved' in put) {
        const stored = await this.ctx.storage.get(label);
        out[label] = {
          put,
          ping: await settle(() => Promise.resolve(stored.ping())),
        };
      } else {
        out[label] = { put };
      }
    }
    return out;
  }
}

export class Child extends DurableObject {
  describeCtxId(expectedName) {
    return describeCtxId(this, expectedName);
  }
}

export class Other extends DurableObject {
  ping() {
    return 'other';
  }
}
