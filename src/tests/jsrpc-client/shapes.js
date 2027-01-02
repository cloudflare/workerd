// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What each client object is to JavaScript: its type and prototype, what
// reflection sees on it, and which names it answers itself rather than
// with an RpcProperty.

import { RpcPromise, RpcProperty, RpcStub } from 'cloudflare:workers';
import { checkRows, describeValue, syncOutcomeOf } from 'helpers';
import { hasToStringTag } from 'which-impl';
import { takeSeen } from 'fixtures';

// The objects a caller holds, each made fresh.
async function makeObjects(env) {
  const counter = await env.ENTRY.counter(1);
  const promise = env.ENTRY.counter(1);
  const actor = env.ACTOR.get(env.ACTOR.idFromName('shapes'));
  return {
    stub: counter,
    promise,
    property: counter.increment,
    bindingProperty: env.ENTRY.add,
    binding: env.ENTRY,
    actor,
    async dispose() {
      counter[Symbol.dispose]();
      // Settled first, so the call is finished before the next test.
      await promise;
      promise[Symbol.dispose]();
    },
  };
}

const kKinds = [
  'stub',
  'promise',
  'property',
  'bindingProperty',
  'binding',
  'actor',
];

function reflect(object) {
  const prototype = Object.getPrototypeOf(object);
  const prototypeName =
    prototype === RpcStub.prototype
      ? 'RpcStub'
      : prototype === RpcPromise.prototype
        ? 'RpcPromise'
        : prototype === RpcProperty.prototype
          ? 'RpcProperty'
          : prototype?.constructor?.name;
  return [
    `typeof ${typeof object}`,
    `prototype ${prototypeName}`,
    `instanceof Function ${object instanceof Function}`,
    `instanceof Object ${object instanceof Object}`,
    `keys ${JSON.stringify(Object.keys(object))}`,
    `ownKeys ${Reflect.ownKeys(object).length}`,
    `'foo' in ${'foo' in object}`,
    `'then' in ${'then' in object}`,
    `hasOwn foo ${Object.hasOwn(object, 'foo')}`,
    `descriptor ${describeValue(Object.getOwnPropertyDescriptor(object, 'foo'))}`,
    `String ${syncOutcomeOf(() => String(object))}`,
    `toString.call ${Object.prototype.toString.call(object)}`,
    `extensible ${Object.isExtensible(object)}`,
  ].join('; ');
}

// What Object.prototype.toString() gives for a JSG type: its C++ name under
// set_tostring_tag, which differs from the name JavaScript sees.
function tag(cppName) {
  return hasToStringTag ? `[object ${cppName}]` : '[object Object]';
}

export const reflection = {
  async test(controller, env) {
    const objects = await makeObjects(env);
    const shape = (type, name, cppName, keys, hasThen) =>
      [
        `typeof ${type}`,
        `prototype ${name}`,
        'instanceof Function false',
        'instanceof Object true',
        `keys ${JSON.stringify(keys)}`,
        `ownKeys ${keys.length}`,
        "'foo' in true",
        `'then' in ${hasThen}`,
        'hasOwn foo false',
        'descriptor undefined',
        `String "${tag(cppName)}"`,
        `toString.call ${tag(cppName)}`,
        'extensible true',
      ].join('; ');
    const expected = {
      stub: shape('function', 'RpcStub', 'JsRpcStub', [], false),
      promise: shape('function', 'RpcPromise', 'JsRpcPromise', [], true),
      property: shape('function', 'RpcProperty', 'JsRpcProperty', [], true),
      bindingProperty: shape(
        'function',
        'RpcProperty',
        'JsRpcProperty',
        [],
        true
      ),
      binding: shape('object', 'Fetcher', 'Fetcher', [], false),
      actor: shape(
        'object',
        'DurableObject',
        'DurableObject',
        ['name', 'id'],
        false
      ),
    };
    checkRows(
      'reflection',
      kKinds.map((kind) => [kind, reflect(objects[kind]), expected[kind]])
    );
    await objects.dispose();
  },
};

// Names that a client object answers itself, or not at all, rather than
// with an RpcProperty.
const kNames = [
  'constructor',
  'toString',
  'valueOf',
  'hasOwnProperty',
  '__proto__',
  'dup',
  'then',
  'catch',
  'finally',
  'call',
  'apply',
  'bind',
  'length',
  'name',
  'prototype',
  'fetch',
  'connect',
  'id',
  'toJSON',
  '0',
  Symbol.dispose,
  Symbol.asyncDispose,
  Symbol.iterator,
  Symbol.toPrimitive,
  Symbol.toStringTag,
];

function describeMember(object, name) {
  return syncOutcomeOf(() => {
    const value = object[name];
    if (value instanceof RpcProperty) return value;
    if (value === Object.getPrototypeOf(object)) return 'the prototype';
    if (typeof value === 'function') return 'local function';
    return value;
  });
}

function nameOf(name) {
  return typeof name === 'symbol' ? name.toString() : name;
}

export const ownNames = {
  async test(controller, env) {
    const objects = await makeObjects(env);
    const local = '"local function"';
    const common = {
      constructor: local,
      toString: local,
      valueOf: local,
      hasOwnProperty: local,
      ['__proto__']: '"the prototype"',
      0: 'undefined',
      'Symbol(Symbol.asyncDispose)': 'undefined',
      'Symbol(Symbol.iterator)': 'undefined',
      'Symbol(Symbol.toPrimitive)': 'undefined',
    };
    const expected = {
      stub: {
        ...common,
        dup: local,
        then: 'undefined',
        'Symbol(Symbol.dispose)': local,
        'Symbol(Symbol.toStringTag)': hasToStringTag
          ? '"JsRpcStub"'
          : 'undefined',
      },
      promise: {
        ...common,
        then: local,
        catch: local,
        finally: local,
        'Symbol(Symbol.dispose)': local,
        'Symbol(Symbol.toStringTag)': hasToStringTag
          ? '"JsRpcPromise"'
          : 'undefined',
      },
      property: {
        ...common,
        then: local,
        catch: local,
        finally: local,
        'Symbol(Symbol.dispose)': 'undefined',
        'Symbol(Symbol.toStringTag)': hasToStringTag
          ? '"JsRpcProperty"'
          : 'undefined',
      },
      bindingProperty: {
        ...common,
        then: local,
        catch: local,
        finally: local,
        'Symbol(Symbol.dispose)': 'undefined',
        'Symbol(Symbol.toStringTag)': hasToStringTag
          ? '"JsRpcProperty"'
          : 'undefined',
      },
      binding: {
        ...common,
        then: 'undefined',
        fetch: local,
        connect: local,
        'Symbol(Symbol.dispose)': 'undefined',
        'Symbol(Symbol.toStringTag)': hasToStringTag
          ? '"Fetcher"'
          : 'undefined',
      },
      actor: {
        ...common,
        then: 'undefined',
        fetch: local,
        connect: local,
        id: 'non-plain {jurisdiction: undefined, name: "shapes"}',
        name: '"shapes"',
        'Symbol(Symbol.dispose)': 'undefined',
        'Symbol(Symbol.toStringTag)': hasToStringTag
          ? '"DurableObject"'
          : 'undefined',
      },
    };
    const rows = [];
    for (const kind of kKinds) {
      for (const name of kNames) {
        rows.push([
          `${kind}[${nameOf(name)}]`,
          describeMember(objects[kind], name),
          Object.hasOwn(expected[kind], nameOf(name))
            ? expected[kind][nameOf(name)]
            : 'RpcProperty',
        ]);
      }
    }
    checkRows('ownNames', rows);
    await objects.dispose();
  },
};

// Symbols JSG puts on every resource type's prototype.
const kNotAnObject =
  "throws TypeError: Failed to construct 'JsRpcStub': constructor " +
  "parameter 1 is not of type 'Object'.";

const kJsgInternals = [
  'Symbol(cloudflare:internal-class)',
  'Symbol(kResourceTypeInspect)',
];

// The prototypes' own members, which an implementation must keep, and the
// constructors' errors, which name the C++ class.
export const prototypes = {
  test() {
    const describe = (prototype) =>
      Reflect.ownKeys(prototype)
        .map(nameOf)
        .filter((name) => !kJsgInternals.includes(name))
        .sort()
        .join(', ');
    const tagged = hasToStringTag ? ', Symbol(Symbol.toStringTag)' : '';
    checkRows('prototypes', [
      [
        'RpcStub',
        describe(RpcStub.prototype),
        `Symbol(Symbol.dispose)${tagged}, constructor, dup`,
      ],
      [
        'RpcPromise',
        describe(RpcPromise.prototype),
        `Symbol(Symbol.dispose)${tagged}, catch, constructor, finally, then`,
      ],
      [
        'RpcProperty',
        describe(RpcProperty.prototype),
        `${tagged.slice(2)}${tagged ? ', ' : ''}catch, constructor, finally, then`,
      ],
      [
        'new RpcPromise()',
        syncOutcomeOf(() => new RpcPromise()),
        'throws TypeError: Illegal constructor',
      ],
      [
        'new RpcProperty()',
        syncOutcomeOf(() => new RpcProperty()),
        'throws TypeError: Illegal constructor',
      ],
      ['new RpcStub()', syncOutcomeOf(() => new RpcStub()), kNotAnObject],
      ['new RpcStub(1)', syncOutcomeOf(() => new RpcStub(1)), kNotAnObject],
      ['new RpcStub({})', syncOutcomeOf(() => new RpcStub({})), 'RpcStub'],
      [
        'RpcStub({})',
        syncOutcomeOf(() => RpcStub({})),
        "throws TypeError: Failed to construct 'JsRpcStub': Please use the " +
          "'new' operator, this object constructor cannot be called as a " +
          'function.',
      ],
    ]);
  },
};

// Each read of a name gives a new RpcProperty, and assigning to a name
// creates an own property that shadows the remote one.
export const identityAndWrites = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    const promise = env.ENTRY.counter(1);
    const property = counter.self;
    const rows = [
      ['stub.x === stub.x', String(counter.x === counter.x), 'false'],
      ['promise.x === promise.x', String(promise.x === promise.x), 'false'],
      ['property.x === property.x', String(property.x === property.x), 'false'],
      [
        'env.ENTRY.x === env.ENTRY.x',
        String(env.ENTRY.x === env.ENTRY.x),
        'false',
      ],
    ];

    counter.increment = 'shadowed';
    rows.push(
      ['stub after write', describeValue(counter.increment), '"shadowed"'],
      [
        'stub keys after write',
        JSON.stringify(Object.keys(counter)),
        '["increment"]',
      ]
    );
    delete counter.increment;
    rows.push([
      'stub after delete',
      describeValue(counter.increment),
      'RpcProperty',
    ]);

    const binding = env.ENTRY;
    binding.add = 'shadowed';
    rows.push([
      'binding after write',
      describeValue(binding.add),
      '"shadowed"',
    ]);
    delete binding.add;
    rows.push([
      'binding after delete',
      describeValue(binding.add),
      'RpcProperty',
    ]);

    promise.then = 'shadowed';
    rows.push([
      'promise.then after write',
      describeValue(promise.then),
      '"shadowed"',
    ]);
    delete promise.then;
    checkRows('identityAndWrites', rows);

    await promise;
    counter[Symbol.dispose]();
    promise[Symbol.dispose]();
  },
};

// JSON.stringify() of a stub, a property or a promise gives undefined, as
// for any function, and sends nothing, though `stub.toJSON` is an
// RpcProperty: nothing calls it. String() and template literals read
// Symbol.toPrimitive,
// which no client object answers, then Object.prototype's toString, so they
// send nothing either.
export const conversions = {
  async test(controller, env) {
    const counter = await env.ENTRY.counter(1);
    takeSeen();
    const promise = env.ENTRY.counter(2);
    const rows = [
      [
        'JSON.stringify(stub)',
        describeValue(JSON.stringify(counter)),
        'undefined',
      ],
      [
        'JSON.stringify(property)',
        describeValue(JSON.stringify(counter.value)),
        'undefined',
      ],
      [
        'JSON.stringify(promise)',
        describeValue(JSON.stringify(promise)),
        'undefined',
      ],
      [
        'JSON.stringify({stub})',
        describeValue(JSON.stringify({ counter })),
        '"{}"',
      ],
      ['template literal', `${counter}`, tag('JsRpcStub')],
      ['String(stub)', String(counter), tag('JsRpcStub')],
      ['stub + ""', counter + '', tag('JsRpcStub')],
      ['String(promise)', String(promise), tag('JsRpcPromise')],
    ];
    // Calls on one stub are delivered in order, so this call's result shows
    // that nothing was sent before it.
    await counter.value;
    rows.push(['seen', takeSeen().join(', '), 'get value']);
    checkRows('conversions', rows);
    counter[Symbol.dispose]();
    (await promise)[Symbol.dispose]();
  },
};
