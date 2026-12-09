// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The shape of each kind of service stub as JavaScript observes it: a service binding, a Durable
// Object stub from a namespace's get(), a `ctx.exports` loopback service stub, and the stub that
// calling the loopback stub returns. All are a `Fetcher` (exported from `cloudflare:workers` as
// `ServiceStub`) or a subclass of it. The same module runs in four services whose compat flags
// differ; each assertion follows the flags of the service it runs in.
// Error messages are pinned where workerd writes them; for errors V8 raises, and for inspect()
// output, only the error name or the leading class name is checked.
// extended-fetcher-shape-test.c++ covers ExtendedFetcher, which workerd's config cannot create.
//
// Covered elsewhere: getRpcMethodForTestOnly() and the reserved method names it rejects, and
// get()/put()/delete() as RPC method names (js-rpc-test.js); inspecting a stub without calling it
// (js-rpc-test.js `logging`); DO stub `id`/`name` values and assigning methods to a DO stub
// (actor-stub-test.js); ctx.exports loopback stubs in props passed to a dynamic Worker
// (worker-loader-test.js); transfer through a startup snapshot (startup-snapshot-bindings-test.js,
// binding-snapshot-test.c++).

import { deepStrictEqual, match, strictEqual, throws } from 'node:assert';
import { inspect } from 'node:util';
import {
  DurableObject,
  RpcStub,
  ServiceStub,
  WorkerEntrypoint,
} from 'cloudflare:workers';

const flags = globalThis.Cloudflare.compatibilityFlags;

export class Target extends WorkerEntrypoint {
  // What a stub passed over RPC arrives as.
  describe(value) {
    return {
      type: typeof value,
      constructor: value.constructor.name,
      isServiceStub: value instanceof ServiceStub,
      keys: Object.keys(value),
    };
  }
}

export class Counter extends DurableObject {}

// Reflect.ownKeys() of `object`, symbols as `@@` and their description.
function ownKeys(object) {
  return Reflect.ownKeys(object).map((key) =>
    typeof key === 'symbol' ? `@@${key.description}` : key
  );
}

function descriptor(object, key) {
  const { value, get, set, ...attributes } = Object.getOwnPropertyDescriptor(
    object,
    key
  );
  strictEqual(get, undefined, String(key));
  strictEqual(set, undefined, String(key));
  return { ...attributes, type: typeof value };
}

const methodProperty = {
  writable: true,
  enumerable: true,
  configurable: true,
  type: 'function',
};
const constructorProperty = {
  writable: true,
  enumerable: false,
  configurable: true,
  type: 'function',
};
const toStringTagProperty = {
  writable: true,
  enumerable: false,
  configurable: true,
  type: 'string',
};

// The methods on ServiceStub.prototype, in order, under this service's compat flags.
function serviceStubMethods() {
  return [
    'fetch',
    'connect',
    ...(flags.service_binding_extra_handlers ? ['queue', 'scheduled'] : []),
    ...(flags.fetcher_no_get_put_delete ? [] : ['get', 'put', 'delete']),
    ...(flags.experimental ? ['getRpcMethodForTestOnly'] : []),
  ];
}

// Own keys of a stub prototype: its methods, then `constructor`, then JSG's symbols.
function prototypeKeys(methods) {
  return [
    ...methods,
    'constructor',
    ...(flags.set_tostring_tag ? ['@@Symbol.toStringTag'] : []),
    '@@cloudflare:internal-class',
    '@@kResourceTypeInspect',
  ];
}

function checkPrototype(proto, name, methods) {
  deepStrictEqual(ownKeys(proto), prototypeKeys(methods));
  for (const key of methods) {
    deepStrictEqual(descriptor(proto, key), methodProperty, key);
    strictEqual(proto[key].name, key);
  }
  deepStrictEqual(descriptor(proto, 'constructor'), constructorProperty);
  strictEqual(proto.constructor.name, name);
  strictEqual(proto.constructor.prototype, proto);
  if (flags.set_tostring_tag) {
    deepStrictEqual(descriptor(proto, Symbol.toStringTag), toStringTagProperty);
    strictEqual(proto[Symbol.toStringTag], name);
  }
  throws(() => new proto.constructor(), {
    name: 'TypeError',
    message: 'Illegal constructor',
  });
  throws(() => proto.constructor(), {
    name: 'TypeError',
    message: 'Illegal constructor',
  });
}

// The prototype chain of `stub`, as constructor names, ending at Object.prototype.
function chain(stub) {
  const names = [];
  for (let p = Object.getPrototypeOf(stub); p; p = Object.getPrototypeOf(p)) {
    names.push(p.constructor.name);
  }
  return names;
}

// What every kind shares. Properties on the prototype chain win over the RPC wildcard; with RPC
// enabled, every other string name except `then` is a new RPC property on each access.
function checkCommon(stub, ownNames) {
  strictEqual(stub instanceof ServiceStub, true);
  strictEqual(stub instanceof RpcStub, false);
  strictEqual(Object.isExtensible(stub), true);

  for (const name of serviceStubMethods()) {
    strictEqual(stub[name], ServiceStub.prototype[name], name);
    strictEqual(name in stub, true, name);
  }
  strictEqual(stub.toString, Object.prototype.toString);
  strictEqual(stub.hasOwnProperty, Object.prototype.hasOwnProperty);

  // Names that are not on the prototype chain under this service's flags.
  const absent = [
    'foo',
    'toJSON',
    ...(flags.service_binding_extra_handlers ? [] : ['queue', 'scheduled']),
    ...(flags.fetcher_no_get_put_delete ? ['get', 'put', 'delete'] : []),
    ...(flags.experimental ? [] : ['getRpcMethodForTestOnly']),
    ...['id', 'name', 'host', 'port'].filter((n) => !ownNames.includes(n)),
  ];
  for (const name of absent) {
    if (flags.rpc) {
      strictEqual(typeof stub[name], 'function', name);
      strictEqual(stub[name].constructor.name, 'RpcProperty', name);
      strictEqual(stub[name] === stub[name], false, name);
      strictEqual(name in stub, true, name);
    } else {
      strictEqual(stub[name], undefined, name);
      strictEqual(name in stub, false, name);
    }
    strictEqual(Object.hasOwn(stub, name), false, name);
    strictEqual(Object.getOwnPropertyDescriptor(stub, name), undefined, name);
  }

  strictEqual(stub.then, undefined);
  strictEqual('then' in stub, false);
  // Symbols never reach the wildcard.
  strictEqual(stub[Symbol.iterator], undefined);
  strictEqual(Symbol.iterator in stub, false);

  // for...in adds the methods of ServiceStub.prototype, which are enumerable.
  deepStrictEqual(Object.keys(stub), ownNames);
  const forIn = [];
  for (const key in stub) forIn.push(key);
  deepStrictEqual(forIn, [...ownNames, ...serviceStubMethods()]);

  strictEqual(String(stub), Object.prototype.toString.call(stub));

  // An own property shadows a prototype method; deleting it uncovers the method again.
  stub.fetch = 1;
  strictEqual(stub.fetch, 1);
  strictEqual(delete stub.fetch, true);
  strictEqual(stub.fetch, ServiceStub.prototype.fetch);
  strictEqual(delete stub.foo, true);
}

const serviceStubCloneError = {
  name: 'DataCloneError',
  message: 'ServiceStub cannot be serialized in this context.',
};

function checkServiceBinding(env) {
  const stub = env.PLAIN;
  strictEqual(typeof stub, 'object');
  strictEqual(Object.getPrototypeOf(stub), ServiceStub.prototype);
  deepStrictEqual(chain(stub), ['Fetcher', 'Object']);
  strictEqual(ServiceStub.name, 'Fetcher');
  checkPrototype(ServiceStub.prototype, 'Fetcher', serviceStubMethods());
  strictEqual(Object.getPrototypeOf(ServiceStub.prototype), Object.prototype);
  strictEqual(Object.getPrototypeOf(ServiceStub), Function.prototype);

  deepStrictEqual(ownKeys(stub), []);
  checkCommon(stub, []);
  throws(() => stub(), { name: 'TypeError' });

  strictEqual(
    Object.prototype.toString.call(stub),
    flags.set_tostring_tag ? '[object Fetcher]' : '[object Object]'
  );
  // JSON.stringify() does not look up `toJSON` through the wildcard.
  strictEqual(JSON.stringify(stub), '{}');
  match(inspect(stub), /^Fetcher \{/);
  throws(() => structuredClone(stub), serviceStubCloneError);
}

function checkDurableObjectStub(env) {
  const stub = env.NS.get(env.NS.idFromName('a'));
  strictEqual(typeof stub, 'object');
  deepStrictEqual(chain(stub), ['DurableObject', 'Fetcher', 'Object']);
  const proto = Object.getPrototypeOf(stub);
  strictEqual(Object.getPrototypeOf(proto), ServiceStub.prototype);
  checkPrototype(proto, 'DurableObject', []);
  // The constructor does not inherit from ServiceStub, only the prototype does.
  strictEqual(Object.getPrototypeOf(proto.constructor), Function.prototype);

  // `name` and `id` are read-only enumerable own data properties, `name` first.
  deepStrictEqual(ownKeys(stub), ['name', 'id']);
  const readonly = { writable: false, enumerable: true, configurable: true };
  deepStrictEqual(descriptor(stub, 'name'), { ...readonly, type: 'string' });
  deepStrictEqual(descriptor(stub, 'id'), { ...readonly, type: 'object' });
  strictEqual(stub.id, stub.id);
  throws(
    () => {
      stub.name = 'b';
    },
    { name: 'TypeError' }
  );

  checkCommon(stub, ['name', 'id']);
  throws(() => stub(), { name: 'TypeError' });

  strictEqual(
    Object.prototype.toString.call(stub),
    flags.set_tostring_tag ? '[object DurableObject]' : '[object Object]'
  );
  strictEqual(JSON.stringify(stub), '{"name":"a","id":{"name":"a"}}');
  match(inspect(stub), /^DurableObject \{/);
  throws(() => structuredClone(stub), serviceStubCloneError);

  // A stub for an ID without a name still has an own `name`, which is undefined.
  const unnamed = env.NS.get(env.NS.newUniqueId());
  deepStrictEqual(ownKeys(unnamed), ['name', 'id']);
  strictEqual(unnamed.name, undefined);
}

function checkLoopbackServiceStub(ctx) {
  const stub = ctx.exports.Target;
  strictEqual(typeof stub, 'function');
  deepStrictEqual(chain(stub), ['LoopbackServiceStub', 'Fetcher', 'Object']);
  const proto = Object.getPrototypeOf(stub);
  strictEqual(Object.getPrototypeOf(proto), ServiceStub.prototype);
  checkPrototype(proto, 'LoopbackServiceStub', []);
  // The constructor does not inherit from ServiceStub, only the prototype does.
  strictEqual(Object.getPrototypeOf(proto.constructor), Function.prototype);
  strictEqual(ctx.exports.Target, stub);

  // Callable, but without a function's own `length`, `name` or `prototype`.
  deepStrictEqual(ownKeys(stub), []);
  checkCommon(stub, []);

  strictEqual(
    Object.prototype.toString.call(stub),
    flags.set_tostring_tag ? '[object LoopbackServiceStub]' : '[object Object]'
  );
  // JSON.stringify() of a callable object is undefined.
  strictEqual(JSON.stringify(stub), undefined);
  match(inspect(stub), /^LoopbackServiceStub \{/);
  throws(() => structuredClone(stub), { name: 'DataCloneError' });

  const optionsType = flags.enable_version_api
    ? 'OptionsWithVersion'
    : 'Options';
  const badOptions = {
    name: 'TypeError',
    message:
      "Failed to execute '(called as function)' on 'LoopbackServiceStub': parameter 1 is not " +
      `of type '${optionsType}'.`,
  };
  throws(() => stub(), badOptions);
  throws(() => stub(5), badOptions);
  // `new` calls it too.
  strictEqual(Object.getPrototypeOf(new stub({})), ServiceStub.prototype);

  // Calling it returns a new plain service stub each time.
  for (const options of [{}, { props: {} }, { props: { a: 1 } }]) {
    const called = stub(options);
    strictEqual(typeof called, 'object');
    strictEqual(Object.getPrototypeOf(called), ServiceStub.prototype);
    deepStrictEqual(ownKeys(called), []);
    strictEqual(stub(options) === called, false);
  }
  const called = stub({ props: {} });
  checkCommon(called, []);
  throws(() => called(), { name: 'TypeError' });
  match(inspect(called), /^Fetcher \{/);
  strictEqual(JSON.stringify(called), '{}');
  throws(() => structuredClone(called), serviceStubCloneError);
}

// What each kind arrives as when passed as an RPC argument.
async function checkRpcTransfer(env, ctx) {
  const fetcher = {
    type: 'object',
    constructor: 'Fetcher',
    isServiceStub: true,
    keys: [],
  };
  deepStrictEqual(await env.PLAIN.describe(env.PLAIN), fetcher);
  // A DO stub serializes one-way, and arrives as a plain service stub without `id` or `name`.
  deepStrictEqual(
    await env.PLAIN.describe(env.NS.get(env.NS.idFromName('a'))),
    fetcher
  );

  if (flags.enable_ctx_exports) {
    deepStrictEqual(
      await env.PLAIN.describe(ctx.exports.Target({ props: {} })),
      fetcher
    );
    let error;
    try {
      await env.PLAIN.describe(ctx.exports.Target);
    } catch (e) {
      error = e;
    }
    strictEqual(error.name, 'DataCloneError');
    strictEqual(
      error.message,
      'Could not serialize object of type "LoopbackServiceStub". This type does not support ' +
        'serialization.'
    );
  }
}

export default {
  async test(ctrl, env, ctx) {
    checkServiceBinding(env);
    checkDurableObjectStub(env);
    if (flags.enable_ctx_exports) {
      checkLoopbackServiceStub(ctx);
    } else {
      strictEqual(ctx.exports, undefined);
    }
    if (flags.rpc) {
      await checkRpcTransfer(env, ctx);
    }
  },
};
