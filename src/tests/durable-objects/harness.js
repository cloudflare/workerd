// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Shared helpers. settle() runs one operation and returns a plain,
// comparable record of everything observable about it: whether it threw
// synchronously, rejected or resolved, the error's constructor, name and
// message, or the described result.
//
// Expectations live in each module's EXPECTED constant, one table per test
// id, and pinner() compares against them. A table can have overlays, whose
// entries replace the table's in some cells:
//   `<id>:legacy` in the cell with the shape flags off (LEGACY_FLAGS);
//   `<id>:ts` in a cell running the TypeScript classes (USING_TS_IMPL),
//     holding the differences a TypeScript class is allowed to have;
//   `<id>:ts:legacy` in a TypeScript cell with the flags off.
// They are merged in that order, so `:ts` wins over `:legacy`.
//
// Regenerating expectations: a value without an expectation is logged as
// `PIN\t<id>\t<name>\t<json>`, and one that differs as `MISMATCH\t...`, both
// with the actual value. To re-pin, delete the table or the entries, run the
// test against the C++ implementation, turn the log into table literals with
//   node src/tests/kv/pins-to-tables.mjs <test.log>
// paste them into EXPECTED and format the file. Only a run against the C++
// classes re-pins a value: the tables are their observed behaviour.

import { deepStrictEqual } from 'node:assert';
import { env } from 'cloudflare:workers';
import { legacyFlags, usingTsImpl } from 'which-impl';

export const NS = env.NS;
export const OTHER = env.OTHER;

// "<constructor> <name>: <message>", or "<name>: <message>" when the
// constructor's name is the error's name.
export function describeError(e) {
  if (e === null || typeof e !== 'object') return `non-error: ${String(e)}`;
  const ctor = e.constructor?.name;
  const label = ctor === e.name ? e.name : `${ctor} ${e.name}`;
  return `${label}: ${e.message}`;
}

// The name of the constructor of `value`'s prototype, read without touching
// `value` itself, whose wildcard property (a stub's) would answer anything.
export function className(value) {
  const proto = Object.getPrototypeOf(value);
  if (proto === null) return '<null prototype>';
  return Object.getOwnPropertyDescriptor(proto, 'constructor')?.value?.name;
}

// The ID prototype's toString(), bound now: tests patch the prototype, its
// methods, Function.prototype.call and an ID's prototype, and a description
// must not go through any of them.
const idToString = Function.prototype.call.bind(
  Object.getPrototypeOf(NS.idFromName('x')).toString
);

// A Durable Object ID, as a plain record: its string form (or `<unique>` for
// a well-formed one when `unique` says the value is random), and the name and
// jurisdiction it reports.
export function describeId(id, { unique = false } = {}) {
  const string = idToString(id);
  return {
    string: unique && /^[0-9a-f]{64}$/.test(string) ? '<unique>' : string,
    name: id.name === undefined ? '<undefined>' : id.name,
    jurisdiction:
      id.jurisdiction === undefined ? '<undefined>' : id.jurisdiction,
  };
}

// A JSON-safe description of a result.
export function describe(value) {
  if (value === undefined) return '<undefined>';
  if (value === null) return null;
  if (typeof value === 'symbol') return String(value);
  if (typeof value !== 'object' && typeof value !== 'function') return value;
  const cls = className(value);
  switch (cls) {
    case 'DurableObjectId':
      return { DurableObjectId: describeId(value) };
    case 'DurableObject':
      return {
        stub: {
          id: describeId(value.id),
          name: value.name === undefined ? '<undefined>' : value.name,
        },
      };
    default:
      // A plain record, such as describeId() makes, describes itself.
      if (
        cls === 'Object' &&
        Object.getPrototypeOf(value) === Object.prototype
      ) {
        return value;
      }
      return { object: cls, typeof: typeof value };
  }
}

function isThenable(value) {
  return (
    value !== null &&
    typeof value === 'object' &&
    typeof Object.getOwnPropertyDescriptor(
      Object.getPrototypeOf(value) ?? {},
      'then'
    )?.value === 'function'
  );
}

export async function settle(fn, describeResult = describe) {
  let returned;
  try {
    returned = fn();
  } catch (e) {
    return { threw: describeError(e) };
  }
  if (!isThenable(returned)) return { returned: describeResult(returned) };
  try {
    return { resolved: describeResult(await returned) };
  } catch (e) {
    return { rejected: describeError(e) };
  }
}

class Matcher {
  constructor(description, test) {
    this.description = description;
    this.test = test;
  }

  toJSON() {
    return `<matching ${this.description}>`;
  }
}

// An expected value that accepts whatever the predicate accepts, for an
// overlay entry whose value a TypeScript class may choose within limits.
export function matching(description, test) {
  return new Matcher(description, test);
}

function isPlainObject(value) {
  const proto = Object.getPrototypeOf(value);
  return proto === Object.prototype || proto === null;
}

function conforms(actual, expected) {
  if (expected instanceof Matcher) return expected.test(actual) === true;
  if (expected === null || typeof expected !== 'object') {
    return Object.is(actual, expected);
  }
  if (actual === null || typeof actual !== 'object') return false;
  if (Array.isArray(expected)) {
    if (!Array.isArray(actual) || actual.length !== expected.length) {
      return false;
    }
  } else if (!isPlainObject(actual)) {
    // An expected plain object matches only a plain object, so that a Map, an
    // array or a class instance does not pass for `{}`.
    return false;
  }
  const keys = Object.keys(expected);
  if (Object.keys(actual).length !== keys.length) return false;
  return keys.every(
    (k) => Object.hasOwn(actual, k) && conforms(actual[k], expected[k])
  );
}

// Compares actual values against a table of expectations, keyed by name,
// collecting every mismatch so that one run reports all of them. A mismatch
// or a missing expectation is logged with the actual value as JSON. An
// expectation that nothing compared against is a failure too.
export function pinner(expected, id) {
  const table = {};
  for (const [overlay, applies] of [
    [id, true],
    [`${id}:legacy`, legacyFlags],
    [`${id}:ts`, usingTsImpl],
    [`${id}:ts:legacy`, usingTsImpl && legacyFlags],
  ]) {
    if (applies) Object.assign(table, expected[overlay]);
  }
  const failures = [];
  const seen = new Set();
  function pin(name, actual) {
    seen.add(name);
    if (!Object.hasOwn(table, name)) {
      console.log(`PIN\t${id}\t${name}\t${JSON.stringify(actual)}`);
      failures.push(`${name}: no expectation`);
      return;
    }
    if (conforms(actual, table[name])) return;
    console.log(`MISMATCH\t${id}\t${name}\t${JSON.stringify(actual)}`);
    let message = `expected ${JSON.stringify(table[name])}`;
    try {
      deepStrictEqual(actual, table[name]);
    } catch (e) {
      message = e.message;
    }
    failures.push(`${name}: ${message}`);
  }
  pin.done = () => {
    for (const name of Object.keys(table)) {
      if (!seen.has(name)) failures.push(`${name}: expectation not used`);
    }
    if (failures.length > 0) throw new Error(failures.join('\n\n'));
  };
  return pin;
}

// A Proxy that logs every trap that runs on `target`, as
// `<path> <trap> <key>`, into `log`. Every trap is recorded, so that an
// empty log shows that nothing at all looked at the value.
export function recorder(log, path, target) {
  const record = (trap, key) =>
    log.push(
      key === undefined ? `${path} ${trap}` : `${path} ${trap} ${String(key)}`
    );
  return new Proxy(target, {
    get(t, key, receiver) {
      record('get', key);
      return Reflect.get(t, key, receiver);
    },
    set(t, key, value, receiver) {
      record('set', key);
      return Reflect.set(t, key, value, receiver);
    },
    has(t, key) {
      record('has', key);
      return Reflect.has(t, key);
    },
    ownKeys(t) {
      record('ownKeys');
      return Reflect.ownKeys(t);
    },
    getOwnPropertyDescriptor(t, key) {
      record('getOwnPropertyDescriptor', key);
      return Reflect.getOwnPropertyDescriptor(t, key);
    },
    defineProperty(t, key, descriptor) {
      record('defineProperty', key);
      return Reflect.defineProperty(t, key, descriptor);
    },
    deleteProperty(t, key) {
      record('deleteProperty', key);
      return Reflect.deleteProperty(t, key);
    },
    getPrototypeOf(t) {
      record('getPrototypeOf');
      return Reflect.getPrototypeOf(t);
    },
    setPrototypeOf(t, proto) {
      record('setPrototypeOf');
      return Reflect.setPrototypeOf(t, proto);
    },
    isExtensible(t) {
      record('isExtensible');
      return Reflect.isExtensible(t);
    },
    preventExtensions(t) {
      record('preventExtensions');
      return Reflect.preventExtensions(t);
    },
    apply(t, thisArg, args) {
      record('apply');
      return Reflect.apply(t, thisArg, args);
    },
    construct(t, args, newTarget) {
      record('construct');
      return Reflect.construct(t, args, newTarget);
    },
  });
}

// Whether `fn` can be called with `new`, found without calling it, so that
// no error message (which names the caller's expression) is involved.
export function isConstructor(fn) {
  try {
    Reflect.construct(String, [], fn);
    return true;
  } catch {
    return false;
  }
}

// A property descriptor, as a plain record.
export function describeProperty(object, key) {
  const d = Object.getOwnPropertyDescriptor(object, key);
  if (d === undefined) return '<absent>';
  const out = {};
  for (const field of ['writable', 'enumerable', 'configurable']) {
    if (field in d) out[field] = d[field];
  }
  for (const field of ['value', 'get', 'set']) {
    if (!(field in d)) continue;
    const v = d[field];
    // A loopback binding is callable but not a Function: no name or length.
    if (typeof v === 'function' && !(v instanceof Function)) {
      out[field] = `callable ${className(v)}`;
    } else if (typeof v === 'function') {
      out[field] = `function ${v.name}/${v.length}`;
    } else if (v === undefined) out[field] = '<undefined>';
    else if (typeof v === 'string') out[field] = v;
    else out[field] = typeof v;
  }
  return out;
}

// The constructor names along `value`'s prototype chain, nearest first.
export function chain(value) {
  const names = [];
  for (let p = Object.getPrototypeOf(value); p !== null;) {
    names.push(
      Object.getOwnPropertyDescriptor(p, 'constructor')?.value?.name ??
        '<no constructor>'
    );
    p = Object.getPrototypeOf(p);
  }
  return names;
}
