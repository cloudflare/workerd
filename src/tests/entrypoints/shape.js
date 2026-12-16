// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Each constructor's shape and its prototype's. Each check takes one class's
// entry from helpers.js and a `ctx` it accepts.

import { deepStrictEqual, match, ok, strictEqual } from 'node:assert';
import { inspect } from 'node:util';
import {
  hasToStringTag,
  immutablePrototypes,
  specCompliantPropertyAttributes,
  usingTsImpl,
} from 'which-impl';
import { attributesOf } from 'helpers';

const kInternalClass = Symbol.for('cloudflare:internal-class');

// A function of length 0, or 2 under spec_compliant_property_attributes,
// named after the class, whose [[Prototype]] is Function.prototype and whose
// own properties are those of any constructor.
export function constructorShape(entry) {
  const C = entry.ctor;
  strictEqual(typeof C, 'function');
  strictEqual(C.name, entry.name);
  strictEqual(C.length, specCompliantPropertyAttributes ? 2 : 0);
  strictEqual(Object.getPrototypeOf(C), Function.prototype);
  deepStrictEqual(Reflect.ownKeys(C), ['length', 'name', 'prototype']);
  strictEqual(attributesOf(C, 'length'), 'datac');
  strictEqual(attributesOf(C, 'name'), 'datac');
  strictEqual(
    attributesOf(C, 'prototype'),
    immutablePrototypes ? 'data' : 'dataw'
  );
  strictEqual(
    Object.getOwnPropertyDescriptor(C, Symbol.hasInstance),
    undefined
  );
}

// `constructor`, then JSG's marks: Symbol.toStringTag under set_tostring_tag,
// the C++ class's name even for DurableObject; the internal-class marker; and
// the inspect hook. No method: the runtime treats the prototype as a marker.
export function prototypeShape(entry) {
  const proto = entry.ctor.prototype;
  strictEqual(Object.getPrototypeOf(proto), Object.prototype);
  const symbols = Reflect.ownKeys(proto).filter((k) => typeof k === 'symbol');
  deepStrictEqual(
    Reflect.ownKeys(proto).filter((k) => typeof k === 'string'),
    ['constructor']
  );
  strictEqual(proto.constructor, entry.ctor);
  strictEqual(attributesOf(proto, 'constructor'), 'datawc');
  const expected = [
    ...(hasToStringTag ? ['Symbol(Symbol.toStringTag)'] : []),
    'Symbol(cloudflare:internal-class)',
    'Symbol(kResourceTypeInspect)',
  ];
  deepStrictEqual(symbols.map(String), expected);
  if (hasToStringTag) {
    strictEqual(proto[Symbol.toStringTag], entry.cppName);
    strictEqual(attributesOf(proto, Symbol.toStringTag), 'datawc');
  }
  strictEqual(proto[kInternalClass], kInternalClass);
  strictEqual(attributesOf(proto, kInternalClass), 'data');
}

// Function.prototype.toString() shows the TypeScript function's source
// where the C++ class shows native code (ledger row 1).
export function sourceText(entry) {
  const text = Function.prototype.toString.call(entry.ctor);
  if (usingTsImpl) {
    ok(text.startsWith(`function ${entry.name}(ctx, env) {`), text);
  } else {
    strictEqual(text, `function ${entry.name}() { [native code] }`);
  }
}

// The constructor's `prototype` can be replaced, but under
// immutable_api_prototypes, as JSG's can.
export function prototypeProperty(entry) {
  const C = entry.ctor;
  const original = C.prototype;
  const replacement = {};
  if (immutablePrototypes) {
    let error;
    try {
      C.prototype = replacement;
    } catch (e) {
      error = e;
    }
    ok(error instanceof TypeError);
    match(error.message, /^Cannot assign to read only property 'prototype'/);
    strictEqual(C.prototype, original);
  } else {
    C.prototype = replacement;
    strictEqual(C.prototype, replacement);
    C.prototype = original;
  }
}

// util.inspect() names the class and shows `ctx` and `env`.
export function inspected(entry, ctx) {
  const instance = new entry.ctor(ctx, { A: 1 });
  const ctxName =
    entry.name === 'DurableObject' ? 'DurableObjectState' : 'ExecutionContext';
  strictEqual(
    inspect(instance, { depth: 0 }),
    `${entry.name} { ctx: [${ctxName}], env: [Object] }`
  );
}
