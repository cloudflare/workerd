// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// DurableObjectId: its own properties and their attributes, its prototype,
// toString() and equals() and their errors, `constructor.name`, how stubs and
// `ctx.id` hand it back, and its facets arm.

import { inspect } from 'node:util';
import {
  NS,
  OTHER,
  describe,
  describeError,
  chain,
  className,
  describeId,
  describeProperty,
  isConstructor,
  pinner,
  settle,
} from 'harness';

export const idShape = {
  test() {
    const pin = pinner(EXPECTED, 'idShape');
    const ids = {
      idFromName: NS.idFromName('a'),
      idFromString: NS.idFromString(NS.idFromName('a').toString()),
      newUniqueId: NS.newUniqueId(),
    };
    for (const [label, id] of Object.entries(ids)) {
      pin(`${label} own keys`, Reflect.ownKeys(id).map(String));
      pin(`${label} keys`, Object.keys(id));
      pin(`${label} name`, describeProperty(id, 'name'));
      pin(`${label} jurisdiction`, describeProperty(id, 'jurisdiction'));
      pin(`${label} JSON`, JSON.stringify(id).replace(/[0-9a-f]{64}/, '<hex>'));
    }
    const id = ids.idFromName;
    const proto = Object.getPrototypeOf(id);
    pin('typeof', typeof id);
    pin('chain', chain(id));
    pin('constructor.name', id.constructor.name);
    pin('class', className(id));
    pin('prototype keys', Reflect.ownKeys(proto).map(String));
    // Symbol.toStringTag is described even where it is absent, so that the
    // legacy cell's overlay can say so.
    for (const key of new Set([
      ...Reflect.ownKeys(proto),
      Symbol.toStringTag,
    ])) {
      pin(`prototype ${String(key)}`, describeProperty(proto, key));
    }
    for (const name of ['toString', 'equals']) {
      pin(`${name} source`, Function.prototype.toString.call(proto[name]));
    }
    pin('Object.prototype.toString', Object.prototype.toString.call(id));
    pin('String()', String(id) === id.toString());
    pin('template literal', `${id}` === id.toString());
    pin('inspect', inspect(id).replace(/[0-9a-f]{64}/, '<hex>'));
    pin(
      'constructor is a global',
      Object.hasOwn(globalThis, 'DurableObjectId')
    );
    pin.done();
  },
};

export const idMutation = {
  async test() {
    const pin = pinner(EXPECTED, 'idMutation');
    const id = NS.idFromName('a');
    pin(
      'assign name',
      await settle(() => {
        id.name = 'b';
      })
    );
    pin('name after assign', id.name);
    pin(
      'define name',
      await settle(() => Object.defineProperty(id, 'name', { value: 'c' }))
    );
    pin('name after define', id.name);
    pin('delete jurisdiction', delete id.jurisdiction);
    pin('jurisdiction in id after delete', 'jurisdiction' in id);
    pin(
      'add property',
      await settle(() => {
        id.extra = 1;
        return id.extra;
      })
    );
    pin(
      'freeze',
      await settle(() => Object.isFrozen(Object.freeze(NS.idFromName('f'))))
    );
    pin.done();
  },
};

export const idMethods = {
  async test(ctrl, env, ctx) {
    const pin = pinner(EXPECTED, 'idMethods');
    const a = NS.idFromName('a');
    const proto = Object.getPrototypeOf(a);
    pin('toString', a.toString());
    pin('toString of another namespace', OTHER.idFromName('a').toString());
    pin('equals same name', a.equals(NS.idFromName('a')));
    pin('equals itself', a.equals(a));
    pin('equals from string', a.equals(NS.idFromString(a.toString())));
    pin('equals other name', a.equals(NS.idFromName('b')));
    pin("equals another namespace's ID", a.equals(OTHER.idFromName('a')));
    const bad = {
      'no argument': [],
      undefined: [undefined],
      null: [null],
      string: [a.toString()],
      'plain object': [{}],
      'object with the ID prototype': [Object.create(proto)],
      stub: [NS.get(a)],
      namespace: [NS],
      'Proxy of the ID': [new Proxy(a, {})],
      'object inheriting from the ID': [Object.create(a)],
    };
    for (const [label, args] of Object.entries(bad)) {
      pin(`equals ${label}`, await settle(() => a.equals(...args)));
    }
    for (const [label, receiver] of Object.entries({
      undefined: undefined,
      null: null,
      number: 42,
      string: a.toString(),
      'plain object': {},
      prototype: proto,
      namespace: NS,
      stub: NS.get(a),
      'Proxy of the ID': new Proxy(a, {}),
      'object inheriting from the ID': Object.create(a),
      'object with the ID prototype': Object.create(proto),
      'loopback namespace': ctx.exports.Counter,
    })) {
      pin(
        `toString on ${label}`,
        await settle(() => proto.toString.call(receiver))
      );
      pin(
        `equals on ${label}`,
        await settle(() => proto.equals.call(receiver, a))
      );
    }
    pin('toString with arguments', a.toString('ignored', 1));
    pin.done();
  },
};

function newOutcome(fn, ...args) {
  try {
    new fn(...args);
    return 'constructed';
  } catch (e) {
    return describeError(e);
  }
}

function callOutcome(fn, ...args) {
  try {
    fn(...args);
    return 'returned';
  } catch (e) {
    return describeError(e);
  }
}

export const idConstructor = {
  test() {
    const pin = pinner(EXPECTED, 'idConstructor');
    const id = NS.idFromName('a');
    const ctor = id.constructor;
    pin('name', ctor.name);
    pin('length', ctor.length);
    pin('own keys', Reflect.ownKeys(ctor).map(String));
    pin('prototype', describeProperty(ctor, 'prototype'));
    pin(
      'prototype is the ID prototype',
      ctor.prototype === Object.getPrototypeOf(id)
    );
    pin('new', newOutcome(ctor));
    pin('new with a string', newOutcome(ctor, id.toString()));
    pin('call', callOutcome(ctor));
    const proto = Object.getPrototypeOf(id);
    for (const name of ['toString', 'equals']) {
      pin(`${name} has prototype`, Object.hasOwn(proto[name], 'prototype'));
      pin(`${name} is a constructor`, isConstructor(proto[name]));
    }
    pin.done();
  },
};

export const stubId = {
  async test() {
    const pin = pinner(EXPECTED, 'stubId');
    const id = NS.idFromName('a');
    const stub = NS.get(id);
    pin('stub.id === id', stub.id === id);
    pin('stub.id === stub.id', stub.id === stub.id);
    pin('stub.name', describe(stub.name));
    pin('stub own keys', Reflect.ownKeys(stub).map(String));
    pin('stub id property', describeProperty(stub, 'id'));
    const byName = NS.getByName('named');
    pin('getByName stub.id', describeId(byName.id));
    pin('getByName stub.name', byName.name);
    pin('getByName stub.id === stub.id', byName.id === byName.id);
    const unique = NS.get(NS.newUniqueId());
    pin('unique stub.name', describe(unique.name));
    pin('stub works', await stub.ping());
    pin.done();
  },
};

export const ctxId = {
  async test() {
    const pin = pinner(EXPECTED, 'ctxId');
    pin('by name', await NS.getByName('ctx-id').describeCtxId('ctx-id'));
    // An ID from idFromString() has no name, but the object it reaches is
    // already running, made by the getByName() above, and its ctx.id still
    // has the name that created it.
    pin(
      'from string',
      await NS.get(
        NS.idFromString(NS.idFromName('ctx-id').toString())
      ).describeCtxId('ctx-id')
    );
    const uniqueId = NS.newUniqueId();
    const unique = await NS.get(uniqueId).describeCtxId();
    pin('unique', { ...unique, string: unique.string === uniqueId.toString() });
    pin.done();
  },
};

export const facetIds = {
  async test() {
    const pin = pinner(EXPECTED, 'facetIds');
    const parent = NS.getByName('facet-parent');
    for (const kind of [
      'withId',
      'withStringId',
      'badId',
      'stubAsId',
      'proxyId',
      'inheritedId',
      'envNamespaceId',
      'nullId',
      'emptyId',
      'recordedId',
    ]) {
      pin(kind, await parent.facet(kind));
    }
    pin.done();
  },
};

const ILLEGAL_INVOCATION =
  'TypeError: Illegal invocation: function called with incorrect `this` reference. See https://developers.cloudflare.com/workers/observability/errors/#illegal-invocation-errors for details.';

// The ID of the name "a" in the test namespace.
const ID_A = 'e4aaa1f3726b0a06520504dcc29836e3962fd21f96048c26b2e8ec890f8c029f';

const EXPECTED = {
  ctxId: {
    'by name': {
      constructor: 'Counter',
      props: {},
      class: 'DurableObjectId',
      string:
        '43710b3e35922054d24cabe5e5ffda71d4057a2732d84e98bcf10245447ca6d1',
      name: 'ctx-id',
      jurisdiction: '<undefined>',
      ownKeys: ['jurisdiction', 'name'],
      sameObjectEachRead: true,
      equalsNamespaceId: true,
    },
    'from string': {
      constructor: 'Counter',
      props: {},
      class: 'DurableObjectId',
      string:
        '43710b3e35922054d24cabe5e5ffda71d4057a2732d84e98bcf10245447ca6d1',
      name: 'ctx-id',
      jurisdiction: '<undefined>',
      ownKeys: ['jurisdiction', 'name'],
      sameObjectEachRead: true,
      equalsNamespaceId: true,
    },
    unique: {
      constructor: 'Counter',
      props: {},
      class: 'DurableObjectId',
      string: true,
      name: '<undefined>',
      jurisdiction: '<undefined>',
      ownKeys: ['jurisdiction', 'name'],
      sameObjectEachRead: true,
      equalsNamespaceId: '<not compared>',
    },
  },
  facetIds: {
    withId: {
      ok: {
        constructor: 'Child',
        props: {},
        class: 'DurableObjectId',
        string:
          '83cb1edd9885a5594b33ad65e293a9b0f89317b9cfc1308e74e9c84f1fd1896b',
        name: 'facet-id',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: true,
      },
    },
    withStringId: {
      ok: { constructor: 'Child', props: {}, stringId: 'string-id' },
    },
    badId: { ok: { constructor: 'Child', props: {}, stringId: '5' } },
    stubAsId: {
      ok: {
        constructor: 'Child',
        props: {},
        stringId: '[object DurableObject]',
      },
    },
    proxyId: { error: ILLEGAL_INVOCATION },
    inheritedId: {
      ok: {
        constructor: 'Child',
        props: {},
        class: 'DurableObjectId',
        string:
          '83cb1edd9885a5594b33ad65e293a9b0f89317b9cfc1308e74e9c84f1fd1896b',
        name: 'facet-id',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: true,
      },
    },
    envNamespaceId: {
      ok: {
        constructor: 'Child',
        props: {},
        class: 'DurableObjectId',
        string:
          '83cb1edd9885a5594b33ad65e293a9b0f89317b9cfc1308e74e9c84f1fd1896b',
        name: 'facet-id',
        jurisdiction: '<undefined>',
        ownKeys: ['jurisdiction', 'name'],
        sameObjectEachRead: true,
        equalsNamespaceId: true,
      },
    },
    nullId: { ok: { constructor: 'Child', props: {}, stringId: 'null' } },
    emptyId: { ok: { constructor: 'Child', props: {}, stringId: '' } },
    recordedId: {
      error: ILLEGAL_INVOCATION,
      log: ['id get Symbol(Symbol.toPrimitive)', 'id get toString'],
    },
  },
  idConstructor: {
    name: 'DurableObjectId',
    length: 0,
    'own keys': ['length', 'name', 'prototype'],
    prototype: {
      writable: true,
      enumerable: false,
      configurable: false,
      value: 'object',
    },
    'prototype is the ID prototype': true,
    new: 'TypeError: Illegal constructor',
    'new with a string': 'TypeError: Illegal constructor',
    call: 'TypeError: Illegal constructor',
    'toString has prototype': false,
    'toString is a constructor': false,
    'equals has prototype': false,
    'equals is a constructor': false,
  },
  idMethods: {
    toString: ID_A,
    'toString of another namespace':
      '8ac16e982ea35b70a988f18d886b61e64327c2968ce37d5a7e887481af47eda1',
    'equals same name': true,
    'equals itself': true,
    'equals from string': true,
    'equals other name': false,
    "equals another namespace's ID": false,
    'equals no argument': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals undefined': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals null': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals string': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals plain object': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals object with the ID prototype': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals stub': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals namespace': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals Proxy of the ID': {
      threw:
        "TypeError: Failed to execute 'equals' on 'DurableObjectId': parameter 1 is not of type 'DurableObjectId'.",
    },
    'equals object inheriting from the ID': { returned: true },
    'toString on undefined': { threw: ILLEGAL_INVOCATION },
    'equals on undefined': { threw: ILLEGAL_INVOCATION },
    'toString on null': { threw: ILLEGAL_INVOCATION },
    'equals on null': { threw: ILLEGAL_INVOCATION },
    'toString on number': { threw: ILLEGAL_INVOCATION },
    'equals on number': { threw: ILLEGAL_INVOCATION },
    'toString on string': { threw: ILLEGAL_INVOCATION },
    'equals on string': { threw: ILLEGAL_INVOCATION },
    'toString on plain object': { threw: ILLEGAL_INVOCATION },
    'equals on plain object': { threw: ILLEGAL_INVOCATION },
    'toString on prototype': { threw: ILLEGAL_INVOCATION },
    'equals on prototype': { threw: ILLEGAL_INVOCATION },
    'toString on namespace': { threw: ILLEGAL_INVOCATION },
    'equals on namespace': { threw: ILLEGAL_INVOCATION },
    'toString on stub': { threw: ILLEGAL_INVOCATION },
    'equals on stub': { threw: ILLEGAL_INVOCATION },
    'toString on Proxy of the ID': { threw: ILLEGAL_INVOCATION },
    'equals on Proxy of the ID': { threw: ILLEGAL_INVOCATION },
    'toString on object inheriting from the ID': { threw: ILLEGAL_INVOCATION },
    'equals on object inheriting from the ID': { threw: ILLEGAL_INVOCATION },
    'toString on object with the ID prototype': { threw: ILLEGAL_INVOCATION },
    'equals on object with the ID prototype': { threw: ILLEGAL_INVOCATION },
    'toString on loopback namespace': { threw: ILLEGAL_INVOCATION },
    'equals on loopback namespace': { threw: ILLEGAL_INVOCATION },
    'toString with arguments': ID_A,
  },
  idMutation: {
    'assign name': {
      threw:
        "TypeError: Cannot assign to read only property 'name' of object '[object DurableObjectId]'",
    },
    'name after assign': 'a',
    'define name': {
      returned: {
        DurableObjectId: {
          string: ID_A,
          name: 'c',
          jurisdiction: '<undefined>',
        },
      },
    },
    'name after define': 'c',
    'delete jurisdiction': true,
    'jurisdiction in id after delete': false,
    'add property': { returned: 1 },
    freeze: { returned: true },
  },
  idShape: {
    'idFromName own keys': ['jurisdiction', 'name'],
    'idFromName keys': ['jurisdiction', 'name'],
    'idFromName name': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: 'a',
    },
    'idFromName jurisdiction': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: '<undefined>',
    },
    'idFromName JSON': '{"name":"a"}',
    'idFromString own keys': ['jurisdiction', 'name'],
    'idFromString keys': ['jurisdiction', 'name'],
    'idFromString name': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: '<undefined>',
    },
    'idFromString jurisdiction': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: '<undefined>',
    },
    'idFromString JSON': '{}',
    'newUniqueId own keys': ['jurisdiction', 'name'],
    'newUniqueId keys': ['jurisdiction', 'name'],
    'newUniqueId name': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: '<undefined>',
    },
    'newUniqueId jurisdiction': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: '<undefined>',
    },
    'newUniqueId JSON': '{}',
    typeof: 'object',
    chain: ['DurableObjectId', 'Object'],
    'constructor.name': 'DurableObjectId',
    class: 'DurableObjectId',
    'prototype keys': [
      'toString',
      'equals',
      'constructor',
      'Symbol(Symbol.toStringTag)',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'prototype toString': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function toString/0',
    },
    'prototype equals': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function equals/1',
    },
    'prototype constructor': {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'function DurableObjectId/0',
    },
    'prototype Symbol(Symbol.toStringTag)': {
      writable: true,
      enumerable: false,
      configurable: true,
      value: 'DurableObjectId',
    },
    'prototype Symbol(cloudflare:internal-class)': {
      writable: false,
      enumerable: false,
      configurable: false,
      value: 'symbol',
    },
    'prototype Symbol(kResourceTypeInspect)': {
      writable: false,
      enumerable: false,
      configurable: true,
      value: 'object',
    },
    'toString source': 'function toString() { [native code] }',
    'equals source': 'function equals() { [native code] }',
    'Object.prototype.toString': '[object DurableObjectId]',
    'String()': true,
    'template literal': true,
    inspect: "DurableObjectId { jurisdiction: undefined, name: 'a' }",
    'constructor is a global': false,
  },
  stubId: {
    'stub.id === id': true,
    'stub.id === stub.id': true,
    'stub.name': 'a',
    'stub own keys': ['name', 'id'],
    'stub id property': {
      writable: false,
      enumerable: true,
      configurable: true,
      value: 'object',
    },
    'getByName stub.id': {
      string:
        'bb95f0cdfdc151a010a738ab9bda8c751056430fb78914c49fca259be4e5402f',
      name: 'named',
      jurisdiction: '<undefined>',
    },
    'getByName stub.name': 'named',
    'getByName stub.id === stub.id': true,
    'unique stub.name': '<undefined>',
    'stub works': 'pong',
  },
  'facetIds:legacy': {
    stubAsId: {
      ok: { constructor: 'Child', props: {}, stringId: '[object Object]' },
    },
  },
  'idMutation:legacy': {
    'assign name': {
      threw:
        "TypeError: Cannot assign to read only property 'name' of object '[object Object]'",
    },
  },
  'idShape:legacy': {
    'prototype keys': [
      'toString',
      'equals',
      'constructor',
      'Symbol(cloudflare:internal-class)',
      'Symbol(kResourceTypeInspect)',
    ],
    'prototype equals': {
      writable: true,
      enumerable: true,
      configurable: true,
      value: 'function equals/0',
    },
    'prototype Symbol(Symbol.toStringTag)': '<absent>',
    'Object.prototype.toString': '[object Object]',
  },
};
