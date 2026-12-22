// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// The objects the server side dispatches to. Every target kind has the same
// members where it can, so the behavior modules compare kinds row by row.
// The Worker calls itself, so the server side runs in the tests' isolate and
// records what it saw in `seen`, which the tests read directly.

import {
  DurableObject,
  RpcStub,
  RpcTarget,
  WorkerEntrypoint,
  env,
} from 'cloudflare:workers';

// What the server side ran, in order: { what, self, args }.
export const seen = [];
export function record(what, self, args) {
  seen.push({ what, self, args: [...args] });
}
export function takeSeen() {
  return seen.splice(0);
}

export const kSymbolName = Symbol.for('jsrpc-dispatch.symbol');

// Names the entrypoint target reserves, and those every target reserves.
export const kEntrypointReserved = [
  'fetch',
  'connect',
  'alarm',
  'webSocketMessage',
  'webSocketClose',
  'webSocketError',
  'dup',
  'constructor',
];
export const kTransientReserved = ['dup', 'constructor'];

// A class that does not extend RpcTarget.
export class PlainClass {
  foo() {
    return 'foo';
  }
}

// A function with own properties, besides `length`, `name` and `prototype`.
export function makeFunction() {
  function fnWithProps(a, b) {
    record('fnWithProps', this, arguments);
    return 'fnWithProps';
  }
  fnWithProps.extra = function () {
    record('fnWithProps.extra', this, arguments);
    return 'extra';
  };
  fnWithProps.data = 'function data';
  return fnWithProps;
}

// The value of the `nested` getter: one property per kind of value a path can
// pass through.
export function makeNested() {
  const nullPrototype = Object.create(null);
  nullPrototype.fn = () => 'nullPrototype.fn';
  const nested = {
    fn() {
      record('nested.fn', this, arguments);
      return 'nested.fn';
    },
    data: 'nested data',
    fetch() {
      return 'nested.fetch';
    },
    inner: {
      deep() {
        record('nested.inner.deep', this, arguments);
        return 'deep';
      },
    },
    text: 'text',
    number: 7,
    array: [1, 2],
    map: new Map([['k', 1]]),
    nullPrototype,
    instance: new PlainClass(),
    target: new Target(),
    fnWithProps: makeFunction(),
    proxyOfPlain: new Proxy({ fn: () => 'proxyOfPlain.fn' }, {}),
    proxyOfTarget: new Proxy(new Target(), {}),
    stub: new RpcStub(new Target()),
    binding: env.ENTRY,
    // An RpcProperty of a stub, held without the stub.
    property: new RpcStub(new Target()).method,
  };
  record('nested getter', nested, []);
  return nested;
}

// A class with the same members over each base class. With
// `recordsConstruction`, the constructor records 'constructor', to show when
// the dispatch constructs the target.
function withMembers(Base, { recordsConstruction = false } = {}) {
  class Members extends Base {
    field = 'class field';
    fieldFn = () => 'class field function';
    #secret = 'private field';

    constructor(...args) {
      super(...args);
      if (recordsConstruction) record('constructor', this, []);
      this.ownFn = () => 'own function';
      this.ownData = 'own data';
    }

    static staticMethod() {
      return 'static';
    }

    #privateMethod() {
      return 'private method';
    }

    method() {
      record('method', this, arguments);
      return 'method';
    }

    usesPrivate() {
      return `${this.#secret}, ${this.#privateMethod()}`;
    }

    get getter() {
      record('getter', this, []);
      return 'getter value';
    }

    get getterFn() {
      record('getterFn', this, []);
      return function () {
        record('getterFn()', this, arguments);
        return 'getterFn result';
      };
    }

    get getterUndefined() {
      record('getterUndefined', this, []);
      return undefined;
    }

    get getterNull() {
      return null;
    }

    set onlySetter(v) {
      record('onlySetter', this, [v]);
    }

    get getterThrows() {
      throw new RangeError('getter threw');
    }

    get getterObjectPrototypeMethod() {
      return Object.prototype.hasOwnProperty;
    }

    get nested() {
      return makeNested();
    }

    toString() {
      return 'overridden toString';
    }

    ['']() {
      return 'empty name';
    }

    ['a.b']() {
      return 'dotted name';
    }

    [0]() {
      return 'index name';
    }

    ['-1']() {
      return 'non-index numeric name';
    }

    [kSymbolName]() {
      return 'symbol name';
    }

    // Reserved names, defined to show they are refused even when present.
    // fetch() also handles a fetch event, which is not RPC.
    fetch(request) {
      return request instanceof Request ? new Response('fetch') : 'fetch';
    }
    connect() {
      return 'connect';
    }
    alarm() {
      return 'alarm';
    }
    webSocketMessage() {
      return 'webSocketMessage';
    }
    webSocketClose() {
      return 'webSocketClose';
    }
    webSocketError() {
      return 'webSocketError';
    }
    dup() {
      return this;
    }
  }

  Members.prototype.protoData = 'prototype data';
  Members.prototype.protoUndefined = undefined;
  Members.prototype.protoNull = null;
  Members.prototype.protoFn = function () {
    record('protoFn', this, arguments);
    return 'protoFn';
  };
  Members.prototype.sameAsObjectPrototype = Object.prototype.hasOwnProperty;
  return Members;
}

export const Target = withMembers(RpcTarget);

// Inherits every member from Target.
export class SubTarget extends Target {}
export const Entry = withMembers(WorkerEntrypoint, {
  recordsConstruction: true,
});
export const Actor = withMembers(DurableObject, { recordsConstruction: true });

// A Durable Object class that extends nothing.
export const Legacy = withMembers(class {}, { recordsConstruction: true });

// The members of a plain object target. Each function declares (arg, env,
// ctx), as a functional entrypoint's methods must.
export function makePlain() {
  const plain = {
    method(arg, env, ctx) {
      record('method', this, arguments);
      return 'method';
    },
    data: 'own data',
    nullValue: null,
    undefinedValue: undefined,
    get getter() {
      record('getter', this, []);
      return 'getter value';
    },
    get getterUndefined() {
      record('getterUndefined', this, []);
      return undefined;
    },
    set onlySetter(v) {
      record('onlySetter', this, [v]);
    },
    hasOwnProperty(arg, env, ctx) {
      return 'own hasOwnProperty';
    },
    nested: {
      fn(arg, env, ctx) {
        record('nested.fn', this, arguments);
        return 'nested.fn';
      },
    },
    ''(arg, env, ctx) {
      return 'empty name';
    },
    'a.b'(arg, env, ctx) {
      return 'dotted name';
    },
    0(arg, env, ctx) {
      return 'index name';
    },
    [kSymbolName](arg, env, ctx) {
      return 'symbol name';
    },
    fetch(arg, env, ctx) {
      return 'fetch';
    },
    connect(arg, env, ctx) {
      return 'connect';
    },
    alarm(arg, env, ctx) {
      return 'alarm';
    },
    webSocketMessage(arg, env, ctx) {
      return 'webSocketMessage';
    },
    webSocketClose(arg, env, ctx) {
      return 'webSocketClose';
    },
    webSocketError(arg, env, ctx) {
      return 'webSocketError';
    },
    dup(arg, env, ctx) {
      return 'dup';
    },
    constructor(arg, env, ctx) {
      return 'own constructor';
    },
  };
  // An own data property named __proto__, which a literal cannot create.
  Object.defineProperty(plain, '__proto__', {
    value: () => 'own __proto__',
    enumerable: true,
    writable: true,
    configurable: true,
  });
  return plain;
}

// A functional entrypoint: an exported plain object, whose methods get `env`
// and `ctx` after the caller's argument.
export const functional = makePlain();

// Methods whose `length` the arity rule refuses: one declaring more than
// (arg, env, ctx), and two whose `length` is out of range.
functional.fourParams = function (a, b, env, ctx) {
  return 'fourParams';
};
functional.longLength = function (arg, env, ctx) {
  return 'longLength';
};
Object.defineProperty(functional.longLength, 'length', { value: 1000 });
functional.negativeLength = function (arg, env, ctx) {
  return 'negativeLength';
};
Object.defineProperty(functional.negativeLength, 'length', { value: -1 });

// A method declaring fewer parameters than (arg, env, ctx) still gets all
// three.
functional.noParams = function () {
  record('noParams', this, arguments);
  return 'noParams';
};

// The last value each Factory method returned, for identity checks.
export const madeByFactory = {};

// Returns values for the caller to pipeline on, or to await.
export class Factory extends WorkerEntrypoint {
  plain() {
    return (madeByFactory.plain = makePlain());
  }
  target() {
    return (madeByFactory.target = new Target());
  }
  number() {
    return 7;
  }
  map() {
    return new Map([['k', 1]]);
  }
  binding() {
    return this.env.ENTRY;
  }
}
