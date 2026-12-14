// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of URL and URLSearchParams: members and their order,
// attributes, names and lengths, statics, Symbol.toStringTag, the runtime
// class marks and the globals' placement.

import { deepStrictEqual, strictEqual, ok } from 'node:assert';
import {
  urlStandard,
  gettersSettersOnPrototype,
  setToStringTag,
} from 'which-impl';
import {
  attributes,
  memberNames,
  kUrlAttributes,
  kReadonlyUrlAttributes,
  kSearchParamsMethods,
} from 'helpers';

const instanceLayout = !urlStandard && !gettersSettersOnPrototype;

// The own accessors of a URL in the legacy-instance layout, in reverse
// WebIDL order.
const kInstanceOrder = [...kUrlAttributes].reverse();

export const urlPrototypeMembers = {
  test() {
    // WebIDL: the attributes, the operations, then the stringifier, whatever
    // the backend and layout.
    deepStrictEqual(memberNames(URL.prototype), [
      ...kUrlAttributes,
      'toJSON',
      'toString',
    ]);
  },
};

export const urlMemberAttributes = {
  test() {
    const proto = URL.prototype;
    for (const name of ['toString', 'toJSON']) {
      const d = Object.getOwnPropertyDescriptor(proto, name);
      strictEqual(attributes(d), 'datawec', name);
      strictEqual(d.value.name, name);
      strictEqual(d.value.length, 0, name);
    }
    for (const name of kUrlAttributes) {
      const d = Object.getOwnPropertyDescriptor(proto, name);
      strictEqual(attributes(d), 'accessorec', name);
      const readonly = kReadonlyUrlAttributes.includes(name);
      strictEqual(d.set === undefined, readonly, name);
      strictEqual(d.get.name, `get ${name}`, name);
      strictEqual(d.get.length, 0, name);
      if (!readonly) {
        strictEqual(d.set.name, `set ${name}`, name);
        strictEqual(d.set.length, 1, name);
      }
    }
  },
};

export const urlStatics = {
  test() {
    // Whatever the backend.
    const statics = ['canParse', 'parse', 'createObjectURL', 'revokeObjectURL'];
    for (const name of statics) {
      const d = Object.getOwnPropertyDescriptor(URL, name);
      strictEqual(attributes(d), 'datawec', name);
      strictEqual(d.value.name, name);
      strictEqual(d.value.length, 1, name);
    }
  },
};

export const searchParamsPrototypeMembers = {
  test() {
    const proto = URLSearchParams.prototype;
    deepStrictEqual(memberNames(proto), ['size', ...kSearchParamsMethods]);
    const size = Object.getOwnPropertyDescriptor(proto, 'size');
    strictEqual(attributes(size), 'accessorec');
    strictEqual(size.set, undefined);
    strictEqual(size.get.name, 'get size');

    const lengths = {
      append: 2,
      delete: 1,
      get: 1,
      getAll: 1,
      has: 1,
      set: 2,
      sort: 0,
      entries: 0,
      keys: 0,
      values: 0,
      forEach: 1,
      toString: 0,
    };
    for (const name of kSearchParamsMethods) {
      const d = Object.getOwnPropertyDescriptor(proto, name);
      strictEqual(attributes(d), 'datawec', name);
      strictEqual(d.value.name, name);
      strictEqual(d.value.length, lengths[name], name);
    }

    const iterator = Object.getOwnPropertyDescriptor(proto, Symbol.iterator);
    strictEqual(attributes(iterator), 'datawc');
    strictEqual(iterator.value, proto.entries);
  },
};

export const constructorAttributes = {
  test() {
    for (const [ctor, name, length] of [
      [URL, 'URL', 1],
      [URLSearchParams, 'URLSearchParams', 0],
    ]) {
      strictEqual(
        attributes(Object.getOwnPropertyDescriptor(ctor, 'name')),
        'datac'
      );
      strictEqual(ctor.name, name);
      strictEqual(
        attributes(Object.getOwnPropertyDescriptor(ctor, 'length')),
        'datac'
      );
      strictEqual(ctor.length, length, name);
      strictEqual(
        attributes(Object.getOwnPropertyDescriptor(ctor, 'prototype')),
        'data',
        name
      );
      const c = Object.getOwnPropertyDescriptor(ctor.prototype, 'constructor');
      strictEqual(attributes(c), 'datawc', name);
      strictEqual(c.value, ctor);
    }
  },
};

// Python Workers accept a Response body by its constructor's name, and
// node:url's urlToHttpOptions() spreads a URL.
export const constructorNamesAndSpread = {
  test() {
    strictEqual(new URL('http://a/').constructor.name, 'URL');
    strictEqual(new URLSearchParams().constructor.name, 'URLSearchParams');
    deepStrictEqual(
      Object.keys({ ...new URL('http://a/?q') }),
      instanceLayout ? kInstanceOrder : []
    );
    deepStrictEqual(Reflect.ownKeys(new URLSearchParams('a=1')), []);
  },
};

export const legacyInstanceProperties = {
  test() {
    const url = new URL('http://a/');
    if (!instanceLayout) {
      deepStrictEqual(Reflect.ownKeys(url), []);
      return;
    }
    deepStrictEqual(Reflect.ownKeys(url), kInstanceOrder);
    for (const name of kInstanceOrder) {
      const d = Object.getOwnPropertyDescriptor(url, name);
      const readonly = kReadonlyUrlAttributes.includes(name);
      strictEqual(attributes(d), 'accessorec', name);
      strictEqual(d.set === undefined, readonly, name);
    }
  },
};

export const legacyInstancePropertiesShadowSubclasses = {
  test() {
    class Sub extends URL {
      get href() {
        return 'override';
      }
    }
    const url = new Sub('http://a/');
    ok(url instanceof URL);
    strictEqual(url.href, instanceLayout ? 'http://a/' : 'override');
    strictEqual(String(url), 'http://a/');
    strictEqual(Object.keys(url).length, instanceLayout ? 12 : 0);
    url.search = 'hello=xyz';
    strictEqual(url.searchParams.get('hello'), 'xyz');
  },
};

export const toStringTagBranding = {
  test() {
    const tag = (v) => Object.prototype.toString.call(v);
    const params = new URLSearchParams('a=1');
    if (!setToStringTag) {
      strictEqual(tag(new URL('http://a/')), '[object Object]');
      strictEqual(tag(params), '[object Object]');
      strictEqual(tag(params.entries()), '[object Iterator]');
      for (const proto of [URL.prototype, URLSearchParams.prototype]) {
        ok(!Object.hasOwn(proto, Symbol.toStringTag));
      }
      return;
    }
    strictEqual(tag(new URL('http://a/')), '[object URL]');
    strictEqual(tag(params), '[object URLSearchParams]');
    for (const [proto, name] of [
      [URL.prototype, 'URL'],
      [URLSearchParams.prototype, 'URLSearchParams'],
    ]) {
      const d = Object.getOwnPropertyDescriptor(proto, Symbol.toStringTag);
      strictEqual(d.value, name);
      strictEqual(attributes(d), 'datawc');
    }
    for (const it of [params.entries(), params.keys(), params.values()]) {
      strictEqual(tag(it), '[object URLSearchParams Iterator]');
    }
  },
};

export const runtimeClassMarks = {
  test() {
    const kInternalClass = Symbol.for('cloudflare:internal-class');
    for (const proto of [URL.prototype, URLSearchParams.prototype]) {
      const d = Object.getOwnPropertyDescriptor(proto, kInternalClass);
      strictEqual(attributes(d), 'data');
      const inspect = Object.getOwnPropertySymbols(proto).find(
        (s) => s.description === 'kResourceTypeInspect'
      );
      ok(inspect !== undefined);
      strictEqual(
        attributes(Object.getOwnPropertyDescriptor(proto, inspect)),
        'datac'
      );
    }
  },
};

export const globalsPlacement = {
  test() {
    const globalProto = Object.getPrototypeOf(globalThis);
    for (const name of ['URL', 'URLSearchParams']) {
      const own = Object.getOwnPropertyDescriptor(globalThis, name);
      const inherited = Object.getOwnPropertyDescriptor(globalProto, name);
      // As WebIDL installs an interface, whatever the flags.
      strictEqual(attributes(own), 'datawc', name);
      strictEqual(inherited, undefined, name);
      strictEqual(globalThis[name].name, name);
    }
  },
};

export const nodeUrlHandsOutTheGlobals = {
  async test() {
    const nodeUrl = await import('node:url');
    strictEqual(nodeUrl.URL, URL);
    strictEqual(nodeUrl.URLSearchParams, URLSearchParams);
  },
};
