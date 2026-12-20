// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The namespace, the ID and the loopback under hostile or unusual use: user
// code replacing the methods and properties a reimplementation might call
// internally, Proxies and look-alikes as receivers and arguments (with a
// trap log that shows nothing looked at them), receivers checked before any
// argument is read, strings that need encoding, values that are falsy but
// present, odd option bags, other namespaces as receivers, IDs crossing
// contexts, and constructor tricks. Built-in prototypes polluted by user code
// are in polluted.js.
//
// Every test restores what it changes in a finally block: the binding and
// the prototypes are shared by every test in the isolate.

import { inspect } from 'node:util';
import { env } from 'cloudflare:workers';
import { usingTsImpl } from 'which-impl';
import {
  NS,
  OTHER,
  className,
  describe,
  describeId,
  pinner,
  recorder,
  settle,
} from 'harness';

// An ID made at the top level, and used by requests.
const TOP_LEVEL_ID = NS.idFromName('top-level');

const NAMESPACE_METHODS = {
  newUniqueId: () => [],
  idFromName: () => ['a'],
  idFromString: (id) => [id.toString()],
  get: (id) => [id],
  getByName: () => ['a'],
  getExisting: (id) => [id],
  jurisdiction: () => [],
};

// Only the C++ classes' functions are native code; the other tables hold for
// both implementations, so this shows that the cell runs the implementation
// it says, whatever functions the prototypes gain.
export const implementation = {
  test(ctrl, handlerEnv, ctx) {
    const pin = pinner(EXPECTED, 'implementation');
    const prototypes = {
      namespace: Object.getPrototypeOf(NS),
      ID: Object.getPrototypeOf(NS.idFromName('a')),
      loopback: Object.getPrototypeOf(ctx.exports.Counter),
    };
    for (const [label, proto] of Object.entries(prototypes)) {
      const functions = Reflect.ownKeys(proto).filter(
        (key) =>
          typeof Object.getOwnPropertyDescriptor(proto, key).value ===
          'function'
      );
      pin(`${label} functions`, functions.map(String));
      // Checked one by one: every function is native in the C++ cells, and none
      // is in the TypeScript cells.
      pin(
        `${label} functions are native code`,
        functions.every(
          (key) =>
            Function.prototype.toString
              .call(proto[key])
              .includes('[native code]') === !usingTsImpl
        )
      );
    }
    pin.done();
  },
};

export const inspectOptions = {
  test(ctrl, handlerEnv, ctx) {
    const pin = pinner(EXPECTED, 'inspectOptions');
    const id = NS.idFromName('a');
    pin('namespace showHidden', inspect(NS, { showHidden: true }));
    pin('namespace compact', inspect(env.NS, { compact: true }));
    pin('namespace depth 0', inspect({ ns: NS }, { depth: 0 }));
    pin('ID showHidden', inspect(id, { showHidden: true }));
    pin('ID depth 0', inspect({ id }, { depth: 0 }));
    pin(
      'loopback showHidden',
      inspect(ctx.exports.Counter, { showHidden: true })
    );
    pin('JSON.stringify namespace', JSON.stringify(NS) ?? '<undefined>');
    pin(
      'JSON.stringify loopback',
      JSON.stringify(ctx.exports.Counter) ?? '<undefined>'
    );
    pin(
      'JSON.stringify loopback in object',
      JSON.stringify({ ns: ctx.exports.Counter })
    );
    pin.done();
  },
};

// Patched methods and properties that the binding's own methods must not go
// through: each call still gives what it gives unpatched.
export const methodsAreReplaceable = {
  async test() {
    const pin = pinner(EXPECTED, 'methodsAreReplaceable');
    const nsProto = Object.getPrototypeOf(NS);
    const id = NS.idFromName('a');
    const idProto = Object.getPrototypeOf(id);
    const saved = {
      idFromName: Object.getOwnPropertyDescriptor(nsProto, 'idFromName'),
      get: Object.getOwnPropertyDescriptor(nsProto, 'get'),
      toString: Object.getOwnPropertyDescriptor(idProto, 'toString'),
      equals: Object.getOwnPropertyDescriptor(idProto, 'equals'),
    };
    let results;
    let stub;
    try {
      nsProto.idFromName = () => NS.idFromString(NS.newUniqueId().toString());
      nsProto.get = () => {
        throw new Error('patched get');
      };
      idProto.toString = () => 'patched';
      idProto.equals = () => {
        throw new Error('patched equals');
      };
      stub = NS.getByName('a');
      results = {
        'getByName with idFromName and get patched': describeId(stub.id),
        'getByName stub name': NS.getByName('a').name,
        'getExisting with get patched': describe(NS.getExisting(id)),
        'idFromString of the real hex with toString patched': describeId(
          NS.idFromString(ID_A)
        ),
        'equals with toString patched': saved.equals.value.call(
          id,
          NS.idFromString(ID_A)
        ),
        'patched toString': id.toString(),
        'String(id) with toString patched': String(id),
      };
    } finally {
      for (const [key, descriptor] of Object.entries(saved)) {
        Object.defineProperty(
          key === 'idFromName' || key === 'get' ? nsProto : idProto,
          key,
          descriptor
        );
      }
    }
    // Restored, the stub made while the methods were patched still works.
    results['restored: stub made while patched'] = describeId(stub.id);
    results['restored: its ping'] = await stub.ping();
    for (const [label, value] of Object.entries(results)) pin(label, value);

    // An own property shadows the prototype method.
    NS.idFromName = () => 'own';
    try {
      pin('own idFromName', NS.idFromName('a'));
      pin('getByName with own idFromName', describeId(NS.getByName('a').id));
    } finally {
      delete NS.idFromName;
    }
    pin('own idFromName removed', describeId(NS.idFromName('a')));
    pin.done();
  },
};

// An ID whose own `name` or `jurisdiction` user code redefined: get(),
// equals() and the stub use what the ID holds, not the property.
export const idPropertiesAreNotRead = {
  async test() {
    const pin = pinner(EXPECTED, 'idPropertiesAreNotRead');
    let reads = 0;
    let jurisdictionReads = 0;
    const id = NS.idFromName('a');
    Object.defineProperty(id, 'name', {
      get() {
        reads++;
        return 'z';
      },
    });
    Object.defineProperty(id, 'jurisdiction', {
      get() {
        jurisdictionReads++;
        return 'eu';
      },
    });
    const stub = NS.get(id);
    pin('stub.name', stub.name);
    pin('stub.id is the ID', stub.id === id);
    pin('equals', id.equals(NS.idFromName('a')));
    pin('equals the other way', NS.idFromName('a').equals(id));
    pin('toString', id.toString());
    pin('getByName z', describeId(NS.getByName('z').id).string === ID_A);
    pin('ping', await stub.ping());
    pin('name getter calls', reads);
    pin('jurisdiction getter calls', jurisdictionReads);
    pin.done();
  },
};

export const detachedMethods = {
  async test() {
    const pin = pinner(EXPECTED, 'detachedMethods');
    const id = NS.idFromName('a');
    const { get, idFromName } = NS;
    const { toString, equals } = id;
    pin('detached get', await settle(() => get(id)));
    pin('detached idFromName', await settle(() => idFromName('a')));
    pin('detached toString', await settle(() => toString()));
    pin('detached equals', await settle(() => equals(id)));
    pin('bound get', await settle(() => NS.get.bind(NS)(id)));
    pin('bound toString', await settle(() => id.toString.bind(id)()));
    pin(
      'bound to another namespace',
      await settle(() => NS.idFromName.bind(OTHER)('a'))
    );
    pin.done();
  },
};

// Every method, called on a wrong receiver with recorded arguments: the
// receiver check comes first, so nothing reads the arguments.
export const receiverCheckedBeforeArguments = {
  async test() {
    const pin = pinner(EXPECTED, 'receiverCheckedBeforeArguments');
    const id = NS.idFromName('a');
    const calls = {};
    for (const method of Object.keys(NAMESPACE_METHODS)) {
      calls[method] = [Object.getPrototypeOf(NS)[method]];
    }
    calls.toString = [Object.getPrototypeOf(id).toString];
    calls.equals = [Object.getPrototypeOf(id).equals];
    for (const [method, [fn]] of Object.entries(calls)) {
      const log = [];
      const outcome = await settle(() =>
        fn.call({}, recorder(log, 'arg1', {}), recorder(log, 'arg2', {}))
      );
      pin(`${method}`, { outcome, log });
    }
    // A bad first argument is reported before any option is read.
    for (const [label, call] of Object.entries({
      'get bad ID': (o) => NS.get({}, o),
      'getExisting bad ID': (o) => NS.getExisting({}, o),
      'getByName throwing toString': (o) =>
        NS.getByName(
          {
            toString() {
              throw new Error('toString threw');
            },
          },
          o
        ),
    })) {
      const log = [];
      const outcome = await settle(() =>
        call(recorder(log, 'options', { routingMode: 'any' }))
      );
      pin(label, { outcome, log });
    }
    pin.done();
  },
};

// Proxies and objects inheriting from the real thing, as receivers and as
// arguments. They are not the object they look like, and no trap runs.
export const lookAlikes = {
  async test() {
    const pin = pinner(EXPECTED, 'lookAlikes');
    const id = NS.idFromName('a');
    const nsProto = Object.getPrototypeOf(NS);
    const idProto = Object.getPrototypeOf(id);
    const revocable = Proxy.revocable(id, {});
    revocable.revoke();
    const cases = {
      'get on a Proxy of the binding': (p) => nsProto.get.call(p(NS), id),
      'get on an object inheriting from the binding': () =>
        Object.create(NS).get(id),
      'toString on a Proxy of the ID': (p) => idProto.toString.call(p(id)),
      'toString on an object inheriting from the ID': () =>
        Object.create(id).toString(),
      'get of a Proxy of the ID': (p) => NS.get(p(id)),
      'get of an object inheriting from the ID': () =>
        NS.get(Object.create(id)),
      'get of a revoked Proxy': () => NS.get(revocable.proxy),
      'equals a Proxy of the ID': (p) => id.equals(p(id)),
      'equals an object inheriting from the ID': () =>
        id.equals(Object.create(id)),
      'equals a revoked Proxy': () => id.equals(revocable.proxy),
      'idFromString of a Proxy of the ID': (p) =>
        describeId(NS.idFromString(p(id))),
    };
    for (const [label, call] of Object.entries(cases)) {
      const log = [];
      const outcome = await settle(() =>
        call((target) => recorder(log, 'proxy', target))
      );
      pin(label, { outcome, log });
    }
    pin.done();
  },
};

// A string with every code unit outside printable ASCII as \uXXXX, so that
// a pin shows lone surrogates and NULs.
function codeUnits(string) {
  if (typeof string !== 'string') return describe(string);
  return string.replace(
    /[^\x20-\x7e]/g,
    (c) => `\\u${c.charCodeAt(0).toString(16).padStart(4, '0')}`
  );
}

// Names that need encoding. A lone surrogate is kept as WTF-8, so it names a
// different object than U+FFFD; a NUL is part of the name.
export const encodedNames = {
  async test() {
    const pin = pinner(EXPECTED, 'encodedNames');
    const names = {
      'lone surrogate': '\ud800',
      'replacement character': '�',
      'lone low surrogate': 'a\udc00b',
      'surrogate pair': '😀',
      NUL: 'a\0b',
      a: 'a',
      'non-ASCII': 'é水😀',
      'long non-ASCII': 'é'.repeat(2048),
    };
    for (const [label, name] of Object.entries(names)) {
      const id = NS.idFromName(name);
      const stub = NS.getByName(name);
      pin(label, {
        string: id.toString(),
        nameRoundTrips: id.name === name,
        name: id.name === name ? '<the same>' : codeUnits(id.name),
        stubName: stub.name === name ? '<the same>' : codeUnits(stub.name),
        stubIdEquals: stub.id.equals(id),
      });
    }
    // The object a lone surrogate names sees the name it was made with.
    pin(
      'lone surrogate ctx.id',
      await NS.getByName('\ud800')
        .describeCtxId()
        .then((r) => codeUnits(r.name))
    );
    pin.done();
  },
};

// Option values that are falsy but present are passed on, not treated as
// absent. jurisdictionConversion and newUniqueIdConversion (arguments.js)
// have the falsy jurisdictions.
export const falsyValues = {
  async test() {
    const pin = pinner(EXPECTED, 'falsyValues');
    const id = NS.idFromName('a');
    const cases = {
      "get routingMode ''": () => NS.get(id, { routingMode: '' }),
      "get locationHint ''": () => NS.get(id, { locationHint: '' }),
      "get version cohort ''": () => NS.get(id, { version: { cohort: '' } }),
      'get version {}': () => NS.get(id, { version: {} }),
      'get retry maxRetries 0': () => NS.get(id, { retry: { maxRetries: 0 } }),
      "idFromName('')": () => describeId(NS.idFromName('')),
      "getByName('') name": () => NS.getByName('').name,
      "idFromString('')": () => NS.idFromString(''),
    };
    for (const [label, call] of Object.entries(cases)) {
      pin(label, await settle(call));
    }
    pin.done();
  },
};

// Strings made from other values: what each conversion calls.
export const stringCoercion = {
  async test() {
    const pin = pinner(EXPECTED, 'stringCoercion');
    const id = NS.idFromName('a');
    const hints = [];
    const cases = {
      'idFromString of an ID': () => describeId(NS.idFromString(id)),
      'idFromString of an ID equals it': () => NS.idFromString(id).equals(id),
      'idFromName of an ID': () => describeId(NS.idFromName(id)),
      'getByName of an ID': () => NS.getByName(id).name,
      'idFromString of an object with toString': () =>
        describeId(NS.idFromString({ toString: () => ID_A })),
      'idFromName with Symbol.toPrimitive': () =>
        describeId(
          NS.idFromName({
            [Symbol.toPrimitive](hint) {
              hints.push(hint);
              return 'x';
            },
          })
        ),
      'idFromName with toString returning an object': () =>
        describeId(
          NS.idFromName({
            toString() {
              return {};
            },
            valueOf: () => 'v',
          })
        ),
      'idFromName with neither returning a primitive': () =>
        NS.idFromName({ toString: () => ({}), valueOf: () => ({}) }),
      'idFromName(-0)': () => describeId(NS.idFromName(-0)).name,
      'idFromName(10n)': () => describeId(NS.idFromName(10n)).name,
      'idFromName(1e21)': () => describeId(NS.idFromName(1e21)).name,
      'idFromName(NaN)': () => describeId(NS.idFromName(NaN)).name,
      'idFromName(true)': () => describeId(NS.idFromName(true)).name,
      'idFromName boxed string': () =>
        describeId(NS.idFromName(new String('a'))).string === ID_A,
      'get locationHint 1n': () => NS.get(id, { locationHint: 1n }),
      'get routingMode boxed': () =>
        NS.get(id, { routingMode: new String('primary-only') }),
    };
    for (const [label, call] of Object.entries(cases)) {
      pin(label, await settle(call));
    }
    pin('Symbol.toPrimitive hints', hints);
    // Arguments past the ones a method takes are never converted.
    let conversions = 0;
    const counted = {
      toString() {
        conversions++;
        return 'x';
      },
    };
    NS.idFromName('a', counted);
    NS.idFromString(ID_A, counted);
    id.toString(counted);
    NS.getByName('a', undefined, counted);
    pin('extra arguments converted', conversions);
    pin.done();
  },
};

// Option bags that are not plain objects.
export const optionBags = {
  async test() {
    const pin = pinner(EXPECTED, 'optionBags');
    const id = NS.idFromName('a');
    const revocable = Proxy.revocable({}, {});
    revocable.revoke();
    const cases = {
      'null-prototype object': Object.assign(Object.create(null), {
        routingMode: 'any',
      }),
      array: Object.assign([], { routingMode: 'any' }),
      'boxed string': new String('primary-only'),
      symbol: Symbol('options'),
      'inherited routingMode': Object.create({ routingMode: 'any' }),
      'revoked Proxy': revocable.proxy,
      'throwing maxRetries getter': {
        retry: {
          get maxRetries() {
            throw new Error('maxRetries getter');
          },
        },
      },
      'throwing cohort getter': {
        version: {
          get cohort() {
            throw new Error('cohort getter');
          },
        },
      },
      'retry maxRetries 11 and timeoutMs 1': {
        retry: { maxRetries: 11, timeoutMs: 1 },
      },
      'retry maxRetries -0': { retry: { maxRetries: -0 } },
      'retry timeoutMs -0': { retry: { timeoutMs: -0 } },
      'retry maxRetries 1n': { retry: { maxRetries: 1n } },
      'retry maxRetries boxed BigInt': { retry: { maxRetries: Object(1n) } },
      'retry maxRetries valueOf': {
        retry: { maxRetries: { valueOf: () => 1 } },
      },
      'version a function': { version: () => {} },
      'version with an inherited cohort': {
        version: Object.create({ cohort: 'beta' }),
      },
    };
    for (const [label, options] of Object.entries(cases)) {
      pin(label, await settle(() => NS.get(id, options)));
    }
    pin.done();
  },
};

// A namespace method called on another namespace works on that one; a
// loopback class, which is no namespace, is refused.
export const otherNamespaceReceivers = {
  async test(ctrl, handlerEnv, ctx) {
    const pin = pinner(EXPECTED, 'otherNamespaceReceivers');
    const proto = Object.getPrototypeOf(NS);
    pin(
      'idFromName on OTHER',
      describeId(proto.idFromName.call(OTHER, 'a')).string ===
        OTHER.idFromName('a').toString()
    );
    pin(
      'get on OTHER with an NS ID',
      await settle(() => proto.get.call(OTHER, NS.idFromName('a')))
    );
    pin(
      'getByName on OTHER pings Other',
      await settle(() =>
        Promise.resolve(proto.getByName.call(OTHER, 'a').ping())
      )
    );
    pin(
      'idFromName on the loopback class',
      await settle(() => proto.idFromName.call(ctx.exports.Child, 'a'))
    );
    pin(
      'idFromName on a jurisdiction() child',
      describeId(proto.idFromName.call(NS.jurisdiction(), 'a')).string === ID_A
    );
    pin.done();
  },
};

// IDs made in one context and used in another.
export const idsCrossContexts = {
  async test() {
    const pin = pinner(EXPECTED, 'idsCrossContexts');
    pin('top-level ID', describeId(TOP_LEVEL_ID));
    pin(
      'top-level ID get',
      await settle(() => Promise.resolve(NS.get(TOP_LEVEL_ID).ping()))
    );
    pin(
      'top-level ID equals a fresh one',
      TOP_LEVEL_ID.equals(NS.idFromName('top-level'))
    );
    pin('inside a Durable Object', await NS.getByName('cross').crossIds());
    pin.done();
  },
};

// What a Durable Object's storage does with the binding objects.
export const storedBindings = {
  async test() {
    const pin = pinner(EXPECTED, 'storedBindings');
    const results = await NS.getByName('stored-bindings').storeBindings();
    for (const [label, result] of Object.entries(results)) pin(label, result);
    pin.done();
  },
};

// The constructors and instances under language tricks.
export const constructorTricks = {
  async test(ctrl, handlerEnv, ctx) {
    const pin = pinner(EXPECTED, 'constructorTricks');
    const id = NS.idFromName('a');
    const ctor = id.constructor;
    const nsCtor = Object.getPrototypeOf(NS).constructor;
    pin(
      'subclass of the ID constructor',
      await settle(() => {
        class X extends ctor {}
        return new X();
      })
    );
    pin(
      'Reflect.construct with another new.target',
      await settle(() => Reflect.construct(ctor, [], function Other() {}))
    );
    pin(
      'Reflect.construct of a function with the ID constructor as new.target',
      await settle(() =>
        className(Reflect.construct(function F() {}, [], ctor))
      )
    );

    const savedHasInstance = Object.getOwnPropertyDescriptor(
      ctor,
      Symbol.hasInstance
    );
    try {
      Object.defineProperty(ctor, Symbol.hasInstance, {
        value: () => true,
        configurable: true,
      });
      pin('instanceof with Symbol.hasInstance overridden', {} instanceof ctor);
      pin(
        'get of a plain object with Symbol.hasInstance overridden',
        await settle(() => NS.get({}))
      );
      pin(
        'equals a plain object with Symbol.hasInstance overridden',
        await settle(() => id.equals({}))
      );
    } finally {
      if (savedHasInstance === undefined) {
        Reflect.deleteProperty(ctor, Symbol.hasInstance);
      } else {
        Object.defineProperty(ctor, Symbol.hasInstance, savedHasInstance);
      }
    }

    const nullProtoId = NS.idFromName('a');
    Object.setPrototypeOf(nullProtoId, null);
    pin(
      'get of an ID with a null prototype',
      await settle(() => NS.get(nullProtoId))
    );
    pin(
      'equals of an ID with a null prototype',
      await settle(() => id.equals(nullProtoId))
    );

    const nsProto = Object.getPrototypeOf(NS);
    Object.setPrototypeOf(NS, null);
    let nullProtoResults;
    try {
      nullProtoResults = {
        'get on the binding with a null prototype': await settle(() =>
          nsProto.get.call(NS, id)
        ),
        'NS.get with a null prototype': await settle(() => NS.get(id)),
      };
    } finally {
      Object.setPrototypeOf(NS, nsProto);
    }
    for (const [label, value] of Object.entries(nullProtoResults)) {
      pin(label, value);
    }

    // Reading caller and arguments: Function.prototype's accessors answer
    // null for the native constructors, and throw for the methods, which JSG
    // makes strict; the callable loopback has no Function.prototype. A
    // TypeScript class constructor is strict and would throw: whether that
    // difference gets a `:ts` overlay is still open.
    for (const [label, fn] of Object.entries({
      'ID constructor': ctor,
      'namespace constructor': nsCtor,
      get: nsProto.get,
      toString: Object.getPrototypeOf(id).toString,
      'loopback namespace': ctx.exports.Counter,
    })) {
      for (const key of ['caller', 'arguments']) {
        pin(`${label} has own ${key}`, Object.hasOwn(fn, key));
        pin(`${label}.${key}`, await settle(() => fn[key]));
      }
    }
    pin.done();
  },
};

// The ID of the name "a" in the test namespace.
const ID_A = 'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f';

const EXPECTED = {
  constructorTricks: {
    'subclass of the ID constructor': {
      threw: 'TypeError: Illegal constructor',
    },
    'Reflect.construct with another new.target': {
      threw: 'TypeError: Illegal constructor',
    },
    'Reflect.construct of a function with the ID constructor as new.target': {
      returned: 'DurableObjectId',
    },
    'instanceof with Symbol.hasInstance overridden': true,
    'get of a plain object with Symbol.hasInstance overridden': {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals a plain object with Symbol.hasInstance overridden': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'get of an ID with a null prototype': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'equals of an ID with a null prototype': { returned: true },
    'get on the binding with a null prototype': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'NS.get with a null prototype': {
      threw: 'TypeError: NS.get is not a function',
    },
    'ID constructor has own caller': false,
    'ID constructor.caller': { returned: null },
    'ID constructor has own arguments': false,
    'ID constructor.arguments': { returned: null },
    'namespace constructor has own caller': false,
    'namespace constructor.caller': { returned: null },
    'namespace constructor has own arguments': false,
    'namespace constructor.arguments': { returned: null },
    'get has own caller': false,
    'get.caller': {
      threw:
        "TypeError: 'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them",
    },
    'get has own arguments': false,
    'get.arguments': {
      threw:
        "TypeError: 'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them",
    },
    'toString has own caller': false,
    'toString.caller': {
      threw:
        "TypeError: 'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them",
    },
    'toString has own arguments': false,
    'toString.arguments': {
      threw:
        "TypeError: 'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them",
    },
    'loopback namespace has own caller': false,
    'loopback namespace.caller': { returned: '<undefined>' },
    'loopback namespace has own arguments': false,
    'loopback namespace.arguments': { returned: '<undefined>' },
  },
  detachedMethods: {
    'detached get': {
      threw:
        'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
    },
    'detached idFromName': {
      threw:
        'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
    },
    'detached toString': {
      threw:
        'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
    },
    'detached equals': {
      threw:
        'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
    },
    'bound get': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'bound toString': { returned: ID_A },
    'bound to another namespace': {
      returned: {
        DurableObjectId: {
          string:
            '8ac16e982ea35b70a988f18d886b61e64327c2968ce37d5a7e887481af47eda1',
          name: 'a',
          jurisdiction: '<undefined>',
        },
      },
    },
  },
  encodedNames: {
    'lone surrogate': {
      string:
        'b9aba7c832648249433dad38cff3a3c2640bb022de09fa0291040ec5ab19b27c',
      nameRoundTrips: false,
      name: '\\ufffd\\ufffd\\ufffd',
      stubName: '\\ufffd\\ufffd\\ufffd',
      stubIdEquals: true,
    },
    'replacement character': {
      string:
        '4510fc1854bccca83da0b2cd25b2c25dae17d5b7c0ea6cdd52caad5d6e386c77',
      nameRoundTrips: true,
      name: '<the same>',
      stubName: '<the same>',
      stubIdEquals: true,
    },
    'lone low surrogate': {
      string:
        '6fe26e6adb85397b9b4d30803cc8089f783cffb302cfebee04446f350945aa55',
      nameRoundTrips: false,
      name: 'a\\ufffd\\ufffd\\ufffdb',
      stubName: 'a\\ufffd\\ufffd\\ufffdb',
      stubIdEquals: true,
    },
    'surrogate pair': {
      string:
        '577c98f0a26594e11c714b38baa68e8f640bfb64fe281c545b6fcb5fab5f1b82',
      nameRoundTrips: true,
      name: '<the same>',
      stubName: '<the same>',
      stubIdEquals: true,
    },
    NUL: {
      string:
        '12c4827bbe5fcf8d1a1fe2c91811e8256fba94f1efcc845444d8566b2a454673',
      nameRoundTrips: true,
      name: '<the same>',
      stubName: '<the same>',
      stubIdEquals: true,
    },
    a: {
      string: ID_A,
      nameRoundTrips: true,
      name: '<the same>',
      stubName: '<the same>',
      stubIdEquals: true,
    },
    'non-ASCII': {
      string:
        '0fe77e0a1f6a429e1f73c2ce67e50d2c594a37b3260207969a1b69055c849d9b',
      nameRoundTrips: true,
      name: '<the same>',
      stubName: '<the same>',
      stubIdEquals: true,
    },
    'long non-ASCII': {
      string:
        '19fb564281b14b5575a24c6bb88d423be6104a434399a03a68d17184b61250cc',
      nameRoundTrips: true,
      name: '<the same>',
      stubName: '<the same>',
      stubIdEquals: true,
    },
    'lone surrogate ctx.id': '\\ufffd\\ufffd\\ufffd',
  },
  falsyValues: {
    "get routingMode ''": { threw: 'RangeError: unknown routingMode: ' },
    "get locationHint ''": {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    "get version cohort ''": {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'get version {}': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'get retry maxRetries 0': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    "idFromName('')": {
      returned: {
        string:
          'e2b7ecbe344ce7c09c47a4306a8a720b3bc528a88dfd185d67bc77a83adf8201',
        name: '',
        jurisdiction: '<undefined>',
      },
    },
    "getByName('') name": { returned: '' },
    "idFromString('')": {
      threw: 'TypeError: Invalid Durable Object ID: must be 64 hex digits',
    },
  },
  idPropertiesAreNotRead: {
    'stub.name': 'a',
    'stub.id is the ID': true,
    equals: true,
    'equals the other way': true,
    toString: ID_A,
    'getByName z': false,
    ping: 'pong',
    'name getter calls': 0,
    'jurisdiction getter calls': 0,
  },
  idsCrossContexts: {
    'top-level ID': {
      string:
        '2ff4dee91b563d8d86bec38aebbefe60301bc25de1e396540517a192f7424d69',
      name: 'top-level',
      jurisdiction: '<undefined>',
    },
    'top-level ID get': { resolved: 'pong' },
    'top-level ID equals a fresh one': true,
    'inside a Durable Object': {
      'env get of ctx.id': { resolved: 'pong' },
      'loopback get of ctx.id': { resolved: 'pong' },
      'loopback get of an env ID': { resolved: 'pong' },
      'env get of a loopback ID': { resolved: 'pong' },
      'ctx.id equals the env ID': true,
      'loopback ID equals the env ID': true,
    },
  },
  implementation: {
    'namespace functions': [
      'newUniqueId',
      'idFromName',
      'idFromString',
      'get',
      'getByName',
      'getExisting',
      'jurisdiction',
      'constructor',
    ],
    'namespace functions are native code': true,
    'ID functions': ['toString', 'equals', 'constructor'],
    'ID functions are native code': true,
    'loopback functions': ['constructor'],
    'loopback functions are native code': true,
  },
  inspectOptions: {
    'namespace showHidden': 'DurableObjectNamespace {}',
    'namespace compact': 'DurableObjectNamespace {}',
    'namespace depth 0': '{ ns: [DurableObjectNamespace] }',
    'ID showHidden': "DurableObjectId { jurisdiction: undefined, name: 'a' }",
    'ID depth 0': '{ id: [DurableObjectId] }',
    'loopback showHidden': 'LoopbackDurableObjectNamespace {}',
    'JSON.stringify namespace': '{}',
    'JSON.stringify loopback': '<undefined>',
    'JSON.stringify loopback in object': '{}',
  },
  lookAlikes: {
    'get on a Proxy of the binding': {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    'get on an object inheriting from the binding': {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    'toString on a Proxy of the ID': {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    'toString on an object inheriting from the ID': {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    'get of a Proxy of the ID': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
    'get of an object inheriting from the ID': {
      outcome: {
        returned: {
          stub: {
            id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
            name: 'a',
          },
        },
      },
      log: [],
    },
    'get of a revoked Proxy': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
    'equals a Proxy of the ID': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
    'equals an object inheriting from the ID': {
      outcome: { returned: true },
      log: [],
    },
    'equals a revoked Proxy': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
    'idFromString of a Proxy of the ID': {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: ['proxy get Symbol(Symbol.toPrimitive)', 'proxy get toString'],
    },
  },
  methodsAreReplaceable: {
    'getByName with idFromName and get patched': {
      string: ID_A,
      name: 'a',
      jurisdiction: '<undefined>',
    },
    'getByName stub name': 'a',
    'getExisting with get patched': {
      stub: {
        id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
        name: 'a',
      },
    },
    'idFromString of the real hex with toString patched': {
      string: ID_A,
      name: '<undefined>',
      jurisdiction: '<undefined>',
    },
    'equals with toString patched': true,
    'patched toString': 'patched',
    'String(id) with toString patched': 'patched',
    'restored: stub made while patched': {
      string: ID_A,
      name: 'a',
      jurisdiction: '<undefined>',
    },
    'restored: its ping': 'pong',
    'own idFromName': 'own',
    'getByName with own idFromName': {
      string: ID_A,
      name: 'a',
      jurisdiction: '<undefined>',
    },
    'own idFromName removed': {
      string: ID_A,
      name: 'a',
      jurisdiction: '<undefined>',
    },
  },
  optionBags: {
    'null-prototype object': { threw: 'RangeError: unknown routingMode: any' },
    array: { threw: 'RangeError: unknown routingMode: any' },
    'boxed string': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    symbol: {
      threw:
        "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 2 is not of type 'GetDurableObjectOptions'.",
    },
    'inherited routingMode': { threw: 'RangeError: unknown routingMode: any' },
    'revoked Proxy': {
      threw: "TypeError: Cannot perform 'get' on a proxy that has been revoked",
    },
    'throwing maxRetries getter': { threw: 'Error: maxRetries getter' },
    'throwing cohort getter': { threw: 'Error: cohort getter' },
    'retry maxRetries 11 and timeoutMs 1': {
      threw: 'RangeError: retry.maxRetries must be an integer between 0 and 10',
    },
    'retry maxRetries -0': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'retry timeoutMs -0': {
      threw:
        'RangeError: retry.timeoutMs must be an integer between 500 and 60000',
    },
    'retry maxRetries 1n': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'retry maxRetries boxed BigInt': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'retry maxRetries valueOf': {
      threw:
        "TypeError: Incorrect type for the 'maxRetries' field on 'RetryOptions': the provided value is not of type 'number'.",
    },
    'version a function': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'version with an inherited cohort': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
  },
  otherNamespaceReceivers: {
    'idFromName on OTHER': true,
    'get on OTHER with an NS ID': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'getByName on OTHER pings Other': { resolved: 'other' },
    'idFromName on the loopback class': {
      threw:
        'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
    },
    'idFromName on a jurisdiction() child': true,
  },
  receiverCheckedBeforeArguments: {
    newUniqueId: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    idFromName: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    idFromString: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    get: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    getByName: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    getExisting: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    jurisdiction: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    toString: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    equals: {
      outcome: {
        threw:
          'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.',
      },
      log: [],
    },
    'get bad ID': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'get' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
    'getExisting bad ID': {
      outcome: {
        threw:
          "TypeError: Failed to execute 'getExisting' on 'DurableObjectNamespace': parameter 1 is not of type 'DurableObjectId'.",
      },
      log: [],
    },
    'getByName throwing toString': {
      outcome: { threw: 'Error: toString threw' },
      log: [],
    },
  },
  storedBindings: {
    ID: {
      put: {
        rejected:
          'DOMException DataCloneError: Could not serialize object of type "DurableObjectId". This type does not support serialization.',
      },
    },
    'env namespace': {
      put: {
        rejected:
          'DOMException DataCloneError: Could not serialize object of type "DurableObjectNamespace". This type does not support serialization.',
      },
    },
    'loopback namespace': {
      put: {
        rejected:
          'DOMException DataCloneError: Could not serialize object of type "LoopbackDurableObjectNamespace". This type does not support serialization.',
      },
    },
    'loopback class': {
      put: {
        rejected:
          'DOMException DataCloneError: Could not serialize object of type "LoopbackDurableObjectClass". This type does not support serialization.',
      },
    },
    'specialized class': {
      put: { resolved: '<undefined>' },
      get: { object: 'DurableObjectClass', typeof: 'object' },
    },
  },
  stringCoercion: {
    'idFromString of an ID': {
      returned: {
        string: ID_A,
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    'idFromString of an ID equals it': { returned: true },
    'idFromName of an ID': {
      returned: {
        string:
          '460e8d0ee33db0abcf04c81b550b732c5955e7af15993f8723eee6593e37c63e',
        name: ID_A,
        jurisdiction: '<undefined>',
      },
    },
    'getByName of an ID': { returned: ID_A },
    'idFromString of an object with toString': {
      returned: {
        string: ID_A,
        name: '<undefined>',
        jurisdiction: '<undefined>',
      },
    },
    'idFromName with Symbol.toPrimitive': {
      returned: {
        string:
          '80012f922daab22444f38c14efa0970098a81c6b515a5152ff68d55fab421e40',
        name: 'x',
        jurisdiction: '<undefined>',
      },
    },
    'idFromName with toString returning an object': {
      returned: {
        string:
          '39ae543f0d6ebb3e6623eed9ffd55b6ad58e3813829cf93a521ff85cb860a195',
        name: 'v',
        jurisdiction: '<undefined>',
      },
    },
    'idFromName with neither returning a primitive': {
      threw: 'TypeError: Cannot convert object to primitive value',
    },
    'idFromName(-0)': { returned: '0' },
    'idFromName(10n)': { returned: '10' },
    'idFromName(1e21)': { returned: '1e+21' },
    'idFromName(NaN)': { returned: 'NaN' },
    'idFromName(true)': { returned: 'true' },
    'idFromName boxed string': { returned: true },
    'get locationHint 1n': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'get routingMode boxed': {
      returned: {
        stub: {
          id: { string: ID_A, name: 'a', jurisdiction: '<undefined>' },
          name: 'a',
        },
      },
    },
    'Symbol.toPrimitive hints': ['string'],
    'extra arguments converted': 0,
  },
};
