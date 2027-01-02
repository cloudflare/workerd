// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The loopback bindings in `ctx.exports`. `ctx.exports.Counter` has a
// namespace, so it is a loopback namespace: a namespace that can also be
// called, as a class, to make a specialized DurableObjectClass.
// `ctx.exports.Child` has none, so it is a loopback class, which the loopback
// namespace is compared against.
//
// A Rust `#[jsg_callable]` replaces the C++ loopback namespace, and this table
// is what it must match: the callable's typeof, own keys and chain, what
// calling it does with each argument, `new`, and the facets it starts.

import { inspect } from 'node:util';
import {
  NS,
  chain,
  className,
  describeId,
  describeProperty,
  pinner,
  recorder,
  settle,
} from 'harness';

// A specialized class, or other result of calling a loopback, as a record.
function describeCall(value) {
  if (value === undefined) return '<undefined>';
  if (value === null || typeof value !== 'object')
    return { typeof: typeof value };
  return { class: className(value), chain: chain(value) };
}

async function shape(pin, label, binding) {
  pin(`${label} typeof`, typeof binding);
  pin(`${label} own keys`, Reflect.ownKeys(binding).map(String));
  pin(`${label} chain`, chain(binding));
  pin(`${label} class`, className(binding));
  pin(
    `${label} Object.prototype.toString`,
    Object.prototype.toString.call(binding)
  );
  pin(`${label} inspect`, inspect(binding));
  pin(`${label} instanceof Function`, binding instanceof Function);
  for (const name of ['call', 'apply', 'bind']) {
    pin(`${label} has ${name}`, name in binding);
  }
  pin(
    `${label} Function.prototype.toString`,
    await settle(() => Function.prototype.toString.call(binding))
  );
  pin(`${label} extensible`, Object.isExtensible(binding));
}

function prototypes(pin, label, binding) {
  for (let p = Object.getPrototypeOf(binding), depth = 0; p !== null; depth++) {
    const ctor = Object.getOwnPropertyDescriptor(p, 'constructor')?.value;
    if (ctor === Object) break;
    pin(`${label} prototype ${depth} keys`, Reflect.ownKeys(p).map(String));
    p = Object.getPrototypeOf(p);
  }
}

const CALL_ARGS = {
  '{}': [{}],
  'no argument': [],
  undefined: [undefined],
  null: [null],
  5: [5],
  string: ['x'],
  '{props: 5}': [{ props: 5 }],
  '{props: null}': [{ props: null }],
  '{props: {a: 1}}': [{ props: { a: 1 } }],
  '{props: {a: 1}} and an extra argument': [{ props: { a: 1 } }, 'extra'],
};

async function calls(pin, label, binding) {
  for (const [args, list] of Object.entries(CALL_ARGS)) {
    pin(
      `${label}(${args})`,
      await settle(() => binding(...list), describeCall)
    );
  }
  pin(`new ${label}({})`, await settle(() => new binding({}), describeCall));
  pin(`new ${label}()`, await settle(() => new binding(), describeCall));
  pin(
    `Reflect.apply ${label} on another receiver`,
    await settle(() => Reflect.apply(binding, {}, [{}]), describeCall)
  );
  pin(
    `Reflect.apply ${label} on the namespace`,
    await settle(() => Reflect.apply(binding, NS, [{}]), describeCall)
  );
  pin(`${label} result is callable`, await settle(() => typeof binding({})));
  {
    const log = [];
    const outcome = await settle(
      () => binding(recorder(log, 'options', { props: { a: 1 } })),
      describeCall
    );
    pin(`${label} reads of its options`, { outcome, log });
  }
  const revocable = Proxy.revocable({}, {});
  revocable.revoke();
  for (const [args, list] of Object.entries({
    symbol: [Symbol('options')],
    'revoked Proxy': [revocable.proxy],
    'inherited props': [Object.create({ props: { a: 1 } })],
    'props a function': [{ props: () => {} }],
    'props an array': [{ props: [1] }],
    'props a Proxy': [{ props: new Proxy({}, {}) }],
    'props a symbol': [{ props: Symbol('p') }],
    'a function': [() => {}],
    'an array': [[]],
  })) {
    pin(
      `${label}(${args})`,
      await settle(() => binding(...list), describeCall)
    );
  }
  pin(
    `Reflect.construct ${label} with another new.target`,
    await settle(
      () => Reflect.construct(binding, [{}], function Other() {}),
      describeCall
    )
  );
  pin(
    `${label} bound to null`,
    await settle(
      () => Function.prototype.bind.call(binding, null)({}),
      describeCall
    )
  );
  pin(
    `${label} through Function.prototype.call`,
    await settle(
      () => Function.prototype.call.call(binding, null, {}),
      describeCall
    )
  );
  pin(
    `${label} called through a getter-throwing props`,
    await settle(() =>
      binding({
        get props() {
          throw new Error('props getter');
        },
      })
    )
  );
}

export const loopbackShape = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'loopbackShape');
    const ns = ctx.exports.Counter;
    const cls = ctx.exports.Child;
    await shape(pin, 'namespace', ns);
    await shape(pin, 'class', cls);
    prototypes(pin, 'namespace', ns);
    prototypes(pin, 'class', cls);
    pin('namespace same object each read', ctx.exports.Counter === ns);
    pin(
      'namespace prototype is the env binding prototype',
      Object.getPrototypeOf(Object.getPrototypeOf(ns)) ===
        Object.getPrototypeOf(NS)
    );
    pin(
      'namespace own property in exports',
      describeProperty(ctx.exports, 'Counter')
    );
    pin('Other in exports', typeof ctx.exports.Other);
    pin.done();
  },
};

export const loopbackCall = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'loopbackCall');
    await calls(pin, 'namespace', ctx.exports.Counter);
    await calls(pin, 'class', ctx.exports.Child);
    pin.done();
  },
};

export const loopbackNamespaceMethods = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'loopbackNamespaceMethods');
    const ns = ctx.exports.Counter;
    const id = ns.idFromName('loopback');
    pin('idFromName', describeId(id));
    pin(
      'idFromName equals the env namespace ID',
      id.equals(NS.idFromName('loopback'))
    );
    pin('newUniqueId', describeId(ns.newUniqueId(), { unique: true }));
    pin('idFromString', describeId(ns.idFromString(id.toString())));
    pin('getByName ping', await ns.getByName('loopback').ping());
    pin('get ping', await ns.get(id).ping());
    pin('jurisdiction eu', await settle(() => ns.jurisdiction('eu')));
    pin(
      'jurisdiction undefined',
      await settle(() => ns.jurisdiction(undefined))
    );
    pin(
      'env namespace method on the loopback',
      await settle(() => Object.getPrototypeOf(NS).idFromName.call(ns, 'a'))
    );
    pin(
      'loopback call on the env namespace',
      await settle(() => Function.prototype.call.call(ns, NS, {}))
    );
    pin.done();
  },
};

// Arguments the loopback namespace refuses, as its methods' receiver: the
// messages name the class whose method ran.
export const loopbackArgumentErrors = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'loopbackArgumentErrors');
    const ns = ctx.exports.Counter;
    const calls = {
      'get({})': () => ns.get({}),
      'get(env ID, 5)': () => ns.get(NS.idFromName('a'), 5),
      'getExisting({})': () => ns.getExisting({}),
      'getByName()': () => ns.getByName(),
      'getByName(a, {routingMode})': () =>
        ns.getByName('a', { routingMode: 'any' }),
      'idFromName()': () => ns.idFromName(),
      'idFromString(zz)': () => ns.idFromString('zz'),
      "idFromString(OTHER's ID)": () =>
        ns.idFromString(env.OTHER.idFromName('a').toString()),
      'newUniqueId(5)': () => ns.newUniqueId(5),
      'jurisdiction(eu)': () => ns.jurisdiction('eu'),
    };
    for (const [label, call] of Object.entries(calls)) {
      pin(label, await settle(call));
    }
    pin.done();
  },
};

// Which stubs a Durable Object can keep in its storage: the `persistent` bit
// that the suite's allow_irrevocable_stub_storage flag gives `ctx.exports`
// namespaces, and their jurisdiction() children, but not env bindings.
export const persistentStubs = {
  async test() {
    const pin = pinner(EXPECTED, 'persistentStubs');
    const results = await NS.getByName('persistent-stubs').storeStubs();
    for (const [label, result] of Object.entries(results)) {
      pin(label, result);
    }
    pin.done();
  },
};

export const loopbackFacets = {
  async test() {
    const pin = pinner(EXPECTED, 'loopbackFacets');
    const parent = NS.getByName('facet-loopback');
    for (const kind of [
      'loopbackNamespace',
      'specializedNamespace',
      'loopbackClass',
      'proxyClass',
      'jurisdictionChildClass',
      'missingClass',
      'nullOptions',
      'recordedOptions',
      'inheritedProps',
      'arrayProps',
      'functionProps',
      'proxyProps',
      'recordedCallOptions',
      'specializedClass',
      'notAClass',
      'namespaceAsClass',
    ]) {
      pin(kind, await parent.facet(kind));
    }
    pin.done();
  },
};

const NOT_IMPLEMENTED =
  'Error: Jurisdiction restrictions are not implemented in workerd.';

// The ID of the name "a" in the test namespace.
const ID_A = 'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f';

const EXPECTED = {
  loopbackArgumentErrors: {
    'get({})': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'get(env ID, 5)': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    'getExisting({})': {
      threw:
        "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'getByName()': {
      threw:
        "TypeError: Failed to execute 'getByName' on 'DurableObjectNamespace': parameter 1 is not of type 'string'.",
    },
    'getByName(a, {routingMode})': {
      threw: 'RangeError: unknown routingMode: any',
    },
    'idFromName()': {
      threw:
        "TypeError: Failed to execute 'idFromName' on 'DurableObjectNamespace': parameter 1 is not of type 'string'.",
    },
    'idFromString(zz)': {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
    "idFromString(OTHER's ID)": {
      threw: 'TypeError: Durable Object ID is not valid for this namespace.',
    },
    'newUniqueId(5)': {
      threw:
        "TypeError: Failed to execute 'newUniqueId' on 'DurableObjectNamespace': parameter 1 is not of type 'NewUniqueIdOptions'.",
    },
    'jurisdiction(eu)': { threw: NOT_IMPLEMENTED },
  },
  loopbackCall: {
    'namespace(5)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectNamespace': parameter 1 is not of type 'Options'.",
    },
    'namespace({})': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace(no argument)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectNamespace': parameter 1 is not of type 'Options'.",
    },
    'namespace(undefined)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace(null)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace(string)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectNamespace': parameter 1 is not of type 'Options'.",
    },
    'namespace({props: 5})': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'namespace({props: null})': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'namespace({props: {a: 1}})': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace({props: {a: 1}} and an extra argument)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'new namespace({})': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'new namespace()': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectNamespace': parameter 1 is not of type 'Options'.",
    },
    'Reflect.apply namespace on another receiver': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'Reflect.apply namespace on the namespace': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace result is callable': { returned: 'object' },
    'namespace reads of its options': {
      outcome: {
        returned: {
          class: 'DurableObjectClass',
          chain: ['DurableObjectClass', 'Object'],
        },
      },
      log: ['options get props'],
    },
    'namespace(symbol)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectNamespace': parameter 1 is not of type 'Options'.",
    },
    'namespace(revoked Proxy)': {
      threw: "TypeError: Cannot perform 'get' on a proxy that has been revoked",
    },
    'namespace(inherited props)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace(props a function)': {
      threw: 'DOMException DataCloneError: () => {} could not be cloned.',
    },
    'namespace(props an array)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace(props a Proxy)': {
      threw: 'DOMException DataCloneError: #<Object> could not be cloned.',
    },
    'namespace(props a symbol)': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'namespace(a function)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace(an array)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'Reflect.construct namespace with another new.target': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace bound to null': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace through Function.prototype.call': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'namespace called through a getter-throwing props': {
      threw: 'Error: props getter',
    },
    'class(5)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectClass': parameter 1 is not of type 'Options'.",
    },
    'class({})': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class(no argument)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectClass': parameter 1 is not of type 'Options'.",
    },
    'class(undefined)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class(null)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class(string)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectClass': parameter 1 is not of type 'Options'.",
    },
    'class({props: 5})': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'class({props: null})': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'class({props: {a: 1}})': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class({props: {a: 1}} and an extra argument)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'new class({})': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'new class()': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectClass': parameter 1 is not of type 'Options'.",
    },
    'Reflect.apply class on another receiver': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'Reflect.apply class on the namespace': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class result is callable': { returned: 'object' },
    'class reads of its options': {
      outcome: {
        returned: {
          class: 'DurableObjectClass',
          chain: ['DurableObjectClass', 'Object'],
        },
      },
      log: ['options get props'],
    },
    'class(symbol)': {
      threw:
        "TypeError: Failed to execute '(called as function)' on 'LoopbackDurableObjectClass': parameter 1 is not of type 'Options'.",
    },
    'class(revoked Proxy)': {
      threw: "TypeError: Cannot perform 'get' on a proxy that has been revoked",
    },
    'class(inherited props)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class(props a function)': {
      threw: 'DOMException DataCloneError: () => {} could not be cloned.',
    },
    'class(props an array)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class(props a Proxy)': {
      threw: 'DOMException DataCloneError: #<Object> could not be cloned.',
    },
    'class(props a symbol)': {
      threw:
        "TypeError: Incorrect type for the 'props' field on 'Options': the provided value is not of type 'Object'.",
    },
    'class(a function)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class(an array)': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'Reflect.construct class with another new.target': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class bound to null': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class through Function.prototype.call': {
      returned: {
        class: 'DurableObjectClass',
        chain: ['DurableObjectClass', 'Object'],
      },
    },
    'class called through a getter-throwing props': {
      threw: 'Error: props getter',
    },
  },
  loopbackFacets: {
    loopbackNamespace: {
      ok: {
        constructor: 'Counter',
        props: {},
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
    },
    specializedNamespace: {
      ok: {
        constructor: 'Counter',
        props: { a: 1 },
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
    },
    loopbackClass: {
      ok: {
        constructor: 'Child',
        props: {},
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
    },
    proxyClass: {
      error:
        "TypeError: Incorrect type for the 'class' field on 'StartupOptions': the provided value is not of type 'DurableObjectClass or LoopbackDurableObjectNamespace or LoopbackColoLocalActorNamespace'.",
    },
    jurisdictionChildClass: {
      error:
        "TypeError: Incorrect type for the 'class' field on 'StartupOptions': the provided value is not of type 'DurableObjectClass or LoopbackDurableObjectNamespace or LoopbackColoLocalActorNamespace'.",
    },
    missingClass: {
      error:
        "TypeError: Incorrect type for the 'class' field on 'StartupOptions': the provided value is not of type 'DurableObjectClass or LoopbackDurableObjectNamespace or LoopbackColoLocalActorNamespace'.",
    },
    nullOptions: {
      error:
        'TypeError: Cannot initialize StartupOptions with required members from an undefined or null value.',
    },
    recordedOptions: {
      ok: { constructor: 'Child', props: {}, stringId: 'recorded' },
      log: ['options has then', 'options get class', 'options get id'],
    },
    inheritedProps: {
      ok: {
        constructor: 'Counter',
        props: { a: 1 },
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
    },
    arrayProps: {
      ok: {
        constructor: 'Counter',
        props: [1, 2],
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
    },
    functionProps: {
      error: 'DOMException DataCloneError: () => {} could not be cloned.',
    },
    proxyProps: {
      error: 'DOMException DataCloneError: #<Object> could not be cloned.',
    },
    recordedCallOptions: {
      ok: {
        constructor: 'Counter',
        props: { a: 1 },
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
      log: ['call options get props'],
    },
    specializedClass: {
      ok: {
        constructor: 'Child',
        props: { a: 1 },
        class: 'DurableObjectId',
        string:
          '89c077173fb9eba575a6f795998e732b3bdd8a7d7fae271eeb80d5fd55634c5c',
        name: 'facet-loopback',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: false,
      },
    },
    notAClass: {
      error:
        "TypeError: Incorrect type for the 'class' field on 'StartupOptions': the provided value is not of type 'DurableObjectClass or LoopbackDurableObjectNamespace or LoopbackColoLocalActorNamespace'.",
    },
    namespaceAsClass: {
      error:
        "TypeError: Incorrect type for the 'class' field on 'StartupOptions': the provided value is not of type 'DurableObjectClass or LoopbackDurableObjectNamespace or LoopbackColoLocalActorNamespace'.",
    },
  },
  loopbackNamespaceMethods: {
    idFromName: {
      string:
        '7eec03cefca98bd664fdcf034b08e28e885d4db3786e073174c8f03d7c238e4e',
      name: 'loopback',
      jurisdiction: '<undefined>',
    },
    'idFromName equals the env namespace ID': true,
    newUniqueId: {
      string: '<unique>',
      name: '<undefined>',
      jurisdiction: '<undefined>',
    },
    idFromString: {
      string:
        '7eec03cefca98bd664fdcf034b08e28e885d4db3786e073174c8f03d7c238e4e',
      name: '<undefined>',
      jurisdiction: '<undefined>',
    },
    'getByName ping': 'pong',
    'get ping': 'pong',
    'jurisdiction eu': { threw: NOT_IMPLEMENTED },
    'jurisdiction undefined': {
      returned: { object: 'DurableObjectNamespace', typeof: 'object' },
    },
    'env namespace method on the loopback': {
      returned: {
        DurableObjectId: {
          string: ID_A,
          name: 'a',
          jurisdiction: '<undefined>',
        },
      },
    },
    'loopback call on the env namespace': {
      returned: { object: 'DurableObjectClass', typeof: 'object' },
    },
  },
  loopbackShape: {
    'namespace typeof': 'function',
    'namespace own keys': [],
    'namespace chain': [
      'LoopbackDurableObjectNamespace',
      'DurableObjectNamespace',
      'Object',
    ],
    'namespace class': 'LoopbackDurableObjectNamespace',
    'namespace Object.prototype.toString':
      '[object LoopbackDurableObjectNamespace]',
    'namespace inspect': 'LoopbackDurableObjectNamespace {}',
    'namespace instanceof Function': false,
    'namespace has call': false,
    'namespace has apply': false,
    'namespace has bind': false,
    'namespace Function.prototype.toString': {
      returned: 'function () { [native code] }',
    },
    'namespace extensible': true,
    'class typeof': 'function',
    'class own keys': [],
    'class chain': [
      'LoopbackDurableObjectClass',
      'DurableObjectClass',
      'Object',
    ],
    'class class': 'LoopbackDurableObjectClass',
    'class Object.prototype.toString': '[object LoopbackDurableObjectClass]',
    'class inspect': 'LoopbackDurableObjectClass {}',
    'class instanceof Function': false,
    'class has call': false,
    'class has apply': false,
    'class has bind': false,
    'class Function.prototype.toString': {
      returned: 'function () { [native code] }',
    },
    'class extensible': true,
    'namespace prototype 0 keys': [
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'namespace prototype 1 keys': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'getExisting',
      'jurisdiction',
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'class prototype 0 keys': [
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'class prototype 1 keys': [
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'namespace same object each read': true,
    'namespace prototype is the env binding prototype': true,
    'namespace own property in exports': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'callable LoopbackDurableObjectNamespace',
    },
    'Other in exports': 'function',
  },
  persistentStubs: {
    'loopback getByName': {
      put: { resolved: '<undefined>' },
      ping: { resolved: 'pong' },
    },
    'loopback get': {
      put: { resolved: '<undefined>' },
      ping: { resolved: 'pong' },
    },
    'loopback jurisdiction() child': {
      put: { resolved: '<undefined>' },
      ping: { resolved: 'pong' },
    },
    'loopback jurisdiction(undefined) child': {
      put: { resolved: '<undefined>' },
      ping: { resolved: 'pong' },
    },
    'env getByName': {
      put: {
        rejected:
          'DOMException DataCloneError: Cannot store this stub because the target worker does not have the allow_irrevocable_stub_storage compatibility flag enabled.',
      },
    },
    'env jurisdiction() child': {
      put: {
        rejected:
          'DOMException DataCloneError: Cannot store this stub because the target worker does not have the allow_irrevocable_stub_storage compatibility flag enabled.',
      },
    },
  },
  'loopbackShape:legacy': {
    'namespace Object.prototype.toString': '[object Object]',
    'class Object.prototype.toString': '[object Object]',
    'namespace prototype 0 keys': [
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'namespace prototype 1 keys': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'getExisting',
      'jurisdiction',
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'class prototype 0 keys': [
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'class prototype 1 keys': [
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
  },
};
