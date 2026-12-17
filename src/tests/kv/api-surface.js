// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of the binding object and its class: prototype chain, own
// properties, method names and lengths, the constructor, toString tag and
// util.inspect output.

import { strictEqual } from 'node:assert';
import { inspect } from 'node:util';
import { env } from 'cloudflare:workers';
import { KV, matching, pinner } from 'harness';
import { usingTsImpl } from 'which-impl';

function describeProperty(object, key) {
  const d = Object.getOwnPropertyDescriptor(object, key);
  if (d === undefined) return '<absent>';
  const out = {};
  for (const field of ['writable', 'enumerable', 'configurable']) {
    if (field in d) out[field] = d[field];
  }
  for (const field of ['value', 'get', 'set']) {
    if (!(field in d)) continue;
    const v = d[field];
    if (typeof v === 'function') out[field] = `function ${v.name}/${v.length}`;
    else if (typeof v === 'string') out[field] = v;
    else if (v === undefined) out[field] = '<undefined>';
    else out[field] = typeof v;
  }
  return out;
}

const METHODS = [
  'get',
  'getWithMetadata',
  'list',
  'put',
  'delete',
  'deleteBulk',
];

// Every function on the binding's prototype, the constructor included, comes
// from the cell's implementation: only the C++ class's are native code. The
// other tables here hold for both, so this is what shows that the cell runs
// the implementation it says, whatever functions the prototype gains.
export const implementation = {
  test() {
    const proto = Object.getPrototypeOf(env.KV);
    const functions = Reflect.ownKeys(proto).filter(
      (key) =>
        typeof Object.getOwnPropertyDescriptor(proto, key).value === 'function'
    );
    strictEqual(functions.includes('get'), true);
    strictEqual(functions.includes('constructor'), true);
    for (const key of functions) {
      strictEqual(
        Function.prototype.toString.call(proto[key]).includes('[native code]'),
        !usingTsImpl,
        String(key)
      );
    }
  },
};

export const bindingIdentity = {
  test(ctrl, handlerEnv) {
    // The handler's env and the importable env hold the same object.
    strictEqual(handlerEnv.KV, env.KV);
    strictEqual(env.KV, env.KV);
  },
};

export const ownProperties = {
  test() {
    const pin = pinner(EXPECTED, 'ownProperties');
    pin('instance own keys', Reflect.ownKeys(KV).map(String));
    pin('instance is extensible', Object.isExtensible(KV));
    pin('instance is frozen', Object.isFrozen(KV));
    pin('typeof instance', typeof KV);
    pin.done();
  },
};

export const prototypeChain = {
  test() {
    const pin = pinner(EXPECTED, 'prototypeChain');
    const proto = Object.getPrototypeOf(KV);
    const chain = [];
    for (let p = proto; p !== null; p = Object.getPrototypeOf(p)) {
      chain.push(
        p === Object.prototype ? 'Object.prototype' : p.constructor?.name
      );
    }
    pin('chain', chain);
    pin('prototype own keys', Reflect.ownKeys(proto).map(String));
    const props = {};
    for (const key of Reflect.ownKeys(proto)) {
      props[String(key)] = describeProperty(proto, key);
    }
    pin('prototype properties', props);
    pin.done();
  },
};

export const methodShape = {
  test() {
    const pin = pinner(EXPECTED, 'methodShape');
    const proto = Object.getPrototypeOf(KV);
    for (const name of METHODS) {
      const fn = proto[name];
      pin(`${name} shape`, {
        name: fn.name,
        length: fn.length,
        ownKeys: Reflect.ownKeys(fn).map(String),
        hasPrototype: 'prototype' in fn,
        protoIsFunctionPrototype:
          Object.getPrototypeOf(fn) === Function.prototype,
      });
      pin(`${name} source`, Function.prototype.toString.call(fn));
      pin(
        `${name} new`,
        (() => {
          try {
            new fn();
            return 'constructed';
          } catch (e) {
            return { type: e.constructor.name, message: e.message };
          }
        })()
      );
    }
    pin.done();
  },
};

export const constructorShape = {
  test() {
    const pin = pinner(EXPECTED, 'constructorShape');
    const Ctor = KV.constructor;
    pin('constructor', {
      name: Ctor.name,
      length: Ctor.length,
      ownKeys: Reflect.ownKeys(Ctor).map(String),
      protoMatches: Ctor.prototype === Object.getPrototypeOf(KV),
      ctorProto: Object.getPrototypeOf(Ctor) === Function.prototype,
    });
    pin('constructor source', Function.prototype.toString.call(Ctor));
    pin(
      'constructor prototype descriptor',
      describeProperty(Ctor, 'prototype')
    );
    pin('KvNamespace global', typeof globalThis.KvNamespace);
    pin('KVNamespace global', typeof globalThis.KVNamespace);
    let err;
    try {
      new Ctor();
    } catch (e) {
      err = { type: e.constructor.name, message: e.message };
    }
    pin('new constructor', err);
    err = undefined;
    try {
      Ctor();
    } catch (e) {
      err = { type: e.constructor.name, message: e.message };
    }
    pin('call constructor', err);
    pin('instanceof', KV instanceof Ctor);
    pin(
      'Object.create instanceof',
      Object.create(Ctor.prototype) instanceof Ctor
    );
    pin.done();
  },
};

export const stringTags = {
  test() {
    const pin = pinner(EXPECTED, 'stringTags');
    pin('toString', Object.prototype.toString.call(KV));
    pin(
      'prototype toString',
      Object.prototype.toString.call(Object.getPrototypeOf(KV))
    );
    pin(
      'String()',
      (() => {
        try {
          return String(KV);
        } catch (e) {
          return e.message;
        }
      })()
    );
    pin(
      'template',
      (() => {
        try {
          return `${KV}`;
        } catch (e) {
          return e.message;
        }
      })()
    );
    pin('JSON.stringify', JSON.stringify(KV));
    pin('JSON.stringify in object', JSON.stringify({ kv: KV }));
    pin(
      'Symbol.toStringTag',
      describeProperty(Object.getPrototypeOf(KV), Symbol.toStringTag)
    );
    pin.done();
  },
};

export const inspectOutput = {
  test() {
    const pin = pinner(EXPECTED, 'inspectOutput');
    pin('inspect', inspect(KV));
    pin('inspect depth 0', inspect({ kv: KV }, { depth: 0 }));
    pin('inspect showHidden', inspect(KV, { showHidden: true }));
    pin('inspect env', inspect(env.KV, { compact: true }));
    pin.done();
  },
};

export const methodsAreReplaceable = {
  test() {
    const proto = Object.getPrototypeOf(KV);
    const saved = Object.getOwnPropertyDescriptor(proto, 'get');
    try {
      proto.get = () => 'patched';
      strictEqual(KV.get('k'), 'patched');
    } finally {
      Object.defineProperty(proto, 'get', saved);
    }
    // An own property on the instance shadows the prototype method.
    KV.list = () => 'own';
    try {
      strictEqual(KV.list(), 'own');
    } finally {
      delete KV.list;
    }
    // Instances take new own properties.
    Object.defineProperty(KV, 'extra', { value: 1, configurable: true });
    strictEqual(KV.extra, 1);
    delete KV.extra;
  },
};

// The prototype's own keys, in order, with toStringTag where the
// set_tostring_tag flag puts it.
function prototypeKeys(withToStringTag) {
  return [
    'get',
    'list',
    'put',
    'getWithMetadata',
    'delete',
    'deleteBulk',
    'constructor',
    ...(withToStringTag ? ['Symbol(Symbol.toStringTag)'] : []),
    'Symbol(cloudflare:internal-class)',
    'Symbol(kResourceTypeInspect)',
  ];
}

function prototypeProperties(withToStringTag) {
  const props = {};
  for (const name of prototypeKeys(false).slice(0, 6)) {
    props[name] = {
      writable: true,
      enumerable: true,
      configurable: true,
      value: `function ${name}/0`,
    };
  }
  props.constructor = {
    writable: true,
    enumerable: false,
    configurable: true,
    value: 'function KvNamespace/0',
  };
  if (withToStringTag) {
    props['Symbol(Symbol.toStringTag)'] = {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'KvNamespace',
    };
  }
  props['Symbol(cloudflare:internal-class)'] = {
    writable: false,
    enumerable: false,
    configurable: false,
    value: 'symbol',
  };
  props['Symbol(kResourceTypeInspect)'] = {
    writable: false,
    enumerable: false,
    configurable: true,
    value: 'object',
  };
  return props;
}

function eachMethod(entry) {
  return Object.fromEntries(
    METHODS.flatMap((name) => Object.entries(entry(name)))
  );
}

// A TypeScript function's source text is its source, not `[native code]`.
// What that text is is not pinned.
const SOURCE_TEXT = matching('a string', (v) => typeof v === 'string');

const EXPECTED = {
  constructorShape: {
    constructor: {
      name: 'KvNamespace',
      length: 0,
      ownKeys: ['length', 'name', 'prototype'],
      protoMatches: true,
      ctorProto: true,
    },
    'constructor source': 'function KvNamespace() { [native code] }',
    'constructor prototype descriptor': {
      writable: true,
      enumerable: false,
      configurable: false,
      value: 'object',
    },
    'KvNamespace global': 'undefined',
    'KVNamespace global': 'undefined',
    'new constructor': { type: 'TypeError', message: 'Illegal constructor' },
    'call constructor': { type: 'TypeError', message: 'Illegal constructor' },
    instanceof: true,
    'Object.create instanceof': true,
  },
  'constructorShape:ts': {
    'constructor source': SOURCE_TEXT,
  },
  inspectOutput: {
    inspect: 'KvNamespace {}',
    'inspect depth 0': '{ kv: [KvNamespace] }',
    'inspect showHidden': 'KvNamespace {}',
    'inspect env': 'KvNamespace {}',
  },
  methodShape: eachMethod((name) => ({
    [`${name} shape`]: {
      name,
      length: 0,
      ownKeys: ['length', 'name'],
      hasPrototype: false,
      protoIsFunctionPrototype: true,
    },
    [`${name} source`]: `function ${name}() { [native code] }`,
    [`${name} new`]: { type: 'TypeError', message: 'fn is not a constructor' },
  })),
  'methodShape:ts': eachMethod((name) => ({
    [`${name} source`]: SOURCE_TEXT,
  })),
  ownProperties: {
    'instance own keys': [],
    'instance is extensible': true,
    'instance is frozen': false,
    'typeof instance': 'object',
  },
  prototypeChain: {
    chain: ['KvNamespace', 'Object.prototype'],
    'prototype own keys': prototypeKeys(true),
    'prototype properties': prototypeProperties(true),
  },
  'prototypeChain:legacy': {
    'prototype own keys': prototypeKeys(false),
    'prototype properties': prototypeProperties(false),
  },
  stringTags: {
    toString: '[object KvNamespace]',
    'prototype toString': '[object KvNamespace]',
    'String()': '[object KvNamespace]',
    template: '[object KvNamespace]',
    'JSON.stringify': '{}',
    'JSON.stringify in object': '{"kv":{}}',
    'Symbol.toStringTag': {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'KvNamespace',
    },
  },
  'stringTags:legacy': {
    toString: '[object Object]',
    'prototype toString': '[object Object]',
    'String()': '[object Object]',
    template: '[object Object]',
    'Symbol.toStringTag': '<absent>',
  },
};
