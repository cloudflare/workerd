// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// What an application can observe of a SQLite-backed Durable Object's storage where an implementation
// is most likely to get it wrong: moving values in and out, reading many rows, errors in the middle
// of that, transactions, converting arguments, and user code that gets in the way. Any other
// implementation of the storage has to pass this unchanged.

import { DurableObject } from 'cloudflare:workers';
import * as assert from 'node:assert';
import { Buffer } from 'node:buffer';
// This module itself, to find its test cases (see the end of the file).
import * as cases from 'worker';

const kTexts = [
  '',
  'a',
  'twelve chars',
  'thirteen char',
  'caf\u00e9',
  '\u{1f600} emoji',
  'nul \0 inside',
  '\u4f60\u597d'.repeat(40),
  'x'.repeat(100_000),
];

// Calls with arguments that need a conversion, or have none, and what the storage does with them.
const kArgumentCases = [
  [
    'get()',
    (s) => s.get(),
    "throws TypeError: Failed to execute 'get' on 'DurableObjectStorage': parameter 1 is not of type 'string or Array'.",
  ],
  ['get(undefined)', (s) => s.get(undefined), 'returns undefined'],
  ['get(null)', (s) => s.get(null), 'returns undefined'],
  ['get(5)', (s) => s.get(5), 'returns undefined'],
  ['get({})', (s) => s.get({}), 'returns undefined'],
  [
    'get(Symbol)',
    (s) => s.get(Symbol('x')),
    'throws TypeError: Cannot convert a Symbol value to a string',
  ],
  ['get([1, null])', (s) => s.get([1, null]), 'returns []'],
  [
    'get([Symbol])',
    (s) => s.get([Symbol('x')]),
    'throws TypeError: Cannot convert a Symbol value to a string',
  ],
  [
    'get(key, 5)',
    (s) => s.get('k', 5),
    "throws TypeError: Failed to execute 'get' on 'DurableObjectStorage': parameter 2 is not of type 'GetOptions'.",
  ],
  ['get(key, null)', (s) => s.get('k', null), 'returns undefined'],
  [
    'get(key, options)',
    (s) => s.get('k', { noCache: 1, allowConcurrency: 'x' }),
    'returns undefined',
  ],
  [
    'list(5)',
    (s) => s.list(5),
    "throws TypeError: Failed to execute 'list' on 'DurableObjectStorage': parameter 1 is not of type 'ListOptions'.",
  ],
  ['list(null)', (s) => s.list(null), 'returns []'],
  [
    'list({limit: 0})',
    (s) => s.list({ limit: 0 }),
    'throws TypeError: List limit must be positive.',
  ],
  [
    'list({limit: -1})',
    (s) => s.list({ limit: -1 }),
    'throws TypeError: List limit must be positive.',
  ],
  ['list({limit: 1.9})', (s) => s.list({ limit: 1.9 }), 'returns []'],
  ["list({limit: '2'})", (s) => s.list({ limit: '2' }), 'returns []'],
  [
    'list({limit: NaN})',
    (s) => s.list({ limit: NaN }),
    'throws TypeError: List limit must be positive.',
  ],
  [
    'list({limit: 2 ** 31})',
    (s) => s.list({ limit: 2 ** 31 }),
    'throws TypeError: Value out of range. Must be between -2147483648 and 2147483647 (inclusive).',
  ],
  [
    'list({limit: Symbol})',
    (s) => s.list({ limit: Symbol('x') }),
    'throws TypeError: Cannot convert a Symbol value to a number',
  ],
  [
    'list({limit: null})',
    (s) => s.list({ limit: null }),
    'throws TypeError: List limit must be positive.',
  ],
  [
    'list({start: 1, end: null})',
    (s) => s.list({ start: 1, end: null }),
    'returns []',
  ],
  [
    'list({start: Symbol})',
    (s) => s.list({ start: Symbol('x') }),
    'throws TypeError: Cannot convert a Symbol value to a string',
  ],
  [
    'list({start, startAfter})',
    (s) => s.list({ start: 'a', startAfter: 'a' }),
    'throws TypeError: list() cannot be called with both start and startAfter values.',
  ],
  [
    'list({start, startAfter, limit: 0})',
    (s) => s.list({ start: 'a', startAfter: 'a', limit: 0 }),
    'throws TypeError: list() cannot be called with both start and startAfter values.',
  ],
  ['list({reverse: 1})', (s) => s.list({ reverse: 1 }), 'returns []'],
  [
    'put()',
    (s) => s.put(),
    "throws TypeError: Failed to execute 'put' on 'DurableObjectStorage': parameter 1 is not of type 'string or object'.",
  ],
  [
    'put(key)',
    (s) => s.put('k'),
    'throws TypeError: put() called with undefined value.',
  ],
  [
    'put(key, undefined)',
    (s) => s.put('k', undefined),
    'throws TypeError: put() called with undefined value.',
  ],
  ['put(5, 1)', (s) => s.put(5, 1), 'returns undefined'],
  ['put(null, 1)', (s) => s.put(null, 1), 'returns undefined'],
  ['put([], 1)', (s) => s.put([], 1), 'returns undefined'],
  [
    'put(Symbol, 1)',
    (s) => s.put(Symbol('x'), 1),
    'throws TypeError: Cannot convert a Symbol value to a string',
  ],
  [
    'put(key, 1, 5)',
    (s) => s.put('k', 1, 5),
    "throws TypeError: Failed to execute 'put' on 'DurableObjectStorage': parameter 3 is not of type 'PutOptions'.",
  ],
  ['put(key, 1, null)', (s) => s.put('k', 1, null), 'returns undefined'],
  [
    'put({a: 1}, 5)',
    (s) => s.put({ a: 1 }, 5),
    'throws TypeError: put() may only be called with a single key-value pair and optional options as put(key, value, options) or with multiple key-value pairs and optional options as put(entries, options)',
  ],
  ['put({a: 1}, null)', (s) => s.put({ a: 1 }, null), 'returns undefined'],
  ['put({a: undefined})', (s) => s.put({ a: undefined }), 'returns undefined'],
  ['put(Date)', (s) => s.put(new Date(0)), 'returns undefined'],
  [
    'delete()',
    (s) => s.delete(),
    "throws TypeError: Failed to execute 'delete' on 'DurableObjectStorage': parameter 1 is not of type 'string or Array'.",
  ],
  ['delete(5)', (s) => s.delete(5), 'returns true'],
  ['delete([5])', (s) => s.delete([5]), 'returns 0'],
  [
    'delete(key, 5)',
    (s) => s.delete('k', 5),
    "throws TypeError: Failed to execute 'delete' on 'DurableObjectStorage': parameter 2 is not of type 'PutOptions'.",
  ],
  [
    'getAlarm(5)',
    (s) => s.getAlarm(5),
    "throws TypeError: Failed to execute 'getAlarm' on 'DurableObjectStorage': parameter 1 is not of type 'GetAlarmOptions'.",
  ],
  ['getAlarm(null)', (s) => s.getAlarm(null), 'returns null'],
  [
    'setAlarm()',
    (s) => s.setAlarm(),
    "throws TypeError: Failed to execute 'setAlarm' on 'DurableObjectStorage': parameter 1 is not of type 'date'.",
  ],
  [
    "setAlarm('5')",
    (s) => s.setAlarm('5'),
    "throws TypeError: Failed to execute 'setAlarm' on 'DurableObjectStorage': parameter 1 is not of type 'date'.",
  ],
  [
    'setAlarm(null)',
    (s) => s.setAlarm(null),
    "throws TypeError: Failed to execute 'setAlarm' on 'DurableObjectStorage': parameter 1 is not of type 'date'.",
  ],
  [
    'setAlarm(0)',
    (s) => s.setAlarm(0),
    'throws TypeError: setAlarm() cannot be called with an alarm time <= 0',
  ],
  [
    'setAlarm(-1)',
    (s) => s.setAlarm(-1),
    'throws TypeError: setAlarm() cannot be called with an alarm time <= 0',
  ],
  [
    'setAlarm(0.5)',
    (s) => s.setAlarm(0.5),
    'throws TypeError: setAlarm() cannot be called with an alarm time <= 0',
  ],
  [
    'setAlarm(NaN)',
    (s) => s.setAlarm(NaN),
    'throws TypeError: The value cannot be converted because it is not a valid Date.',
  ],
  [
    'setAlarm(1e300)',
    (s) => s.setAlarm(1e300),
    "throws TypeError: This API doesn't support dates after 2189.",
  ],
  [
    'setAlarm(-1e300)',
    (s) => s.setAlarm(-1e300),
    "throws TypeError: This API doesn't support dates before 1687.",
  ],
  [
    'setAlarm(invalid Date)',
    (s) => s.setAlarm(new Date(NaN)),
    'throws TypeError: The value cannot be converted because it is not a valid Date.',
  ],
  [
    'setAlarm(time, 5)',
    (s) => s.setAlarm(8e12, 5),
    "throws TypeError: Failed to execute 'setAlarm' on 'DurableObjectStorage': parameter 2 is not of type 'SetAlarmOptions'.",
  ],
  [
    'deleteAlarm(5)',
    (s) => s.deleteAlarm(5),
    "throws TypeError: Failed to execute 'deleteAlarm' on 'DurableObjectStorage': parameter 1 is not of type 'SetAlarmOptions'.",
  ],
  [
    'deleteAll(5)',
    (s) => s.deleteAll(5),
    "throws TypeError: Failed to execute 'deleteAll' on 'DurableObjectStorage': parameter 1 is not of type 'PutOptions'.",
  ],
  [
    'transaction()',
    (s) => s.transaction(),
    "throws TypeError: Failed to execute 'transaction' on 'DurableObjectStorage': parameter 1 is not of type 'function'.",
  ],
  [
    'transaction(5)',
    (s) => s.transaction(5),
    "throws TypeError: Failed to execute 'transaction' on 'DurableObjectStorage': parameter 1 is not of type 'function'.",
  ],
  [
    'transaction(f, 5)',
    (s) => s.transaction(async () => 1, 5),
    "throws TypeError: Failed to execute 'transaction' on 'DurableObjectStorage': parameter 2 is not of type 'TransactionOptions'.",
  ],
  [
    'transaction(f, {asOfTime})',
    (s) => s.transaction(async () => 1, { asOfTime: 'x' }),
    "throws TypeError: Incorrect type for the 'asOfTime' field on 'TransactionOptions': the provided value is not of type 'date'.",
  ],
  [
    'transactionSync()',
    (s) => s.transactionSync(),
    "throws TypeError: Failed to execute 'transactionSync' on 'DurableObjectStorage': parameter 1 is not of type 'function'.",
  ],
  [
    'transactionSync(5)',
    (s) => s.transactionSync(5),
    "throws TypeError: Failed to execute 'transactionSync' on 'DurableObjectStorage': parameter 1 is not of type 'function'.",
  ],
  [
    'kv.get()',
    (s) => s.kv.get(),
    "throws TypeError: Failed to execute 'get' on 'SyncKvStorage': parameter 1 is not of type 'string'.",
  ],
  ['kv.get(5)', (s) => s.kv.get(5), 'returns undefined'],
  [
    'kv.get(Symbol)',
    (s) => s.kv.get(Symbol('x')),
    'throws TypeError: Cannot convert a Symbol value to a string',
  ],
  [
    'kv.list(5)',
    (s) => [...s.kv.list(5)],
    "throws TypeError: Failed to execute 'list' on 'SyncKvStorage': parameter 1 is not of type 'ListOptions'.",
  ],
  [
    'kv.list(null)',
    (s) => [...s.kv.list(null)],
    'returns [["",1],["a",1],["k",1],["null",1]]',
  ],
  [
    'kv.list({limit: 0})',
    (s) => [...s.kv.list({ limit: 0 })],
    'throws TypeError: List limit must be positive.',
  ],
  [
    'kv.list({limit: 2 ** 31})',
    (s) => [...s.kv.list({ limit: 2 ** 31 })],
    'throws TypeError: Value out of range. Must be between -2147483648 and 2147483647 (inclusive).',
  ],
  [
    'kv.list({limit: Symbol})',
    (s) => [...s.kv.list({ limit: Symbol('x') })],
    'throws TypeError: Cannot convert a Symbol value to a number',
  ],
  [
    'kv.list({start, startAfter})',
    (s) => [...s.kv.list({ start: 'a', startAfter: 'a' })],
    'throws TypeError: list() cannot be called with both start and startAfter values.',
  ],
  [
    'kv.put()',
    (s) => s.kv.put(),
    "throws TypeError: Failed to execute 'put' on 'SyncKvStorage': parameter 1 is not of type 'string'.",
  ],
  [
    'kv.put(key)',
    (s) => s.kv.put('k'),
    "throws TypeError: Failed to execute 'put' on 'SyncKvStorage': parameter 2 is not of type 'Value'.",
  ],
  [
    'kv.put(key, undefined)',
    (s) => s.kv.put('k', undefined),
    'returns undefined',
  ],
  ['kv.put(5, 1)', (s) => s.kv.put(5, 1), 'returns undefined'],
  [
    'kv.delete()',
    (s) => s.kv.delete(),
    "throws TypeError: Failed to execute 'delete' on 'SyncKvStorage': parameter 1 is not of type 'string'.",
  ],
  ['kv.delete(5)', (s) => s.kv.delete(5), 'returns true'],
  [
    'sql.exec()',
    (s) => s.sql.exec(),
    "throws TypeError: Failed to execute 'exec' on 'SqlStorage': parameter 1 is not of type 'String'.",
  ],
  [
    'sql.exec(5)',
    (s) => s.sql.exec(5),
    'throws Error: near "5": syntax error at offset 0: SQLITE_ERROR',
  ],
  [
    'sql.exec(null)',
    (s) => s.sql.exec(null),
    'throws Error: near "null": syntax error at offset 0: SQLITE_ERROR',
  ],
  [
    'sql.exec(q, Symbol)',
    (s) => s.sql.exec('SELECT ?', Symbol('x')),
    'throws TypeError: Cannot convert a Symbol value to a string',
  ],
  [
    'sql.exec(q, {})',
    (s) => s.sql.exec('SELECT ?', {}).toArray(),
    'returns [{"?":"[object Object]"}]',
  ],
  [
    'sql.exec(q, 5n)',
    (s) => s.sql.exec('SELECT ? AS v', 5n).toArray(),
    'throws TypeError: Cannot convert a BigInt value to a number',
  ],
  [
    'sql.exec(q, true)',
    (s) => s.sql.exec('SELECT ? AS v', true).toArray(),
    'returns [{"v":"true"}]',
  ],
  [
    'sql.exec(q, [1])',
    (s) => s.sql.exec('SELECT ? AS v', [1]).toArray(),
    'returns [{"v":"1"}]',
  ],
  [
    'sql.exec(q, undefined)',
    (s) => s.sql.exec('SELECT ? AS v', undefined).toArray(),
    'returns [{"v":null}]',
  ],
  [
    'sql.exec(String)',
    (s) => s.sql.exec(new String('SELECT 1 AS v')).toArray(),
    'returns [{"v":1}]',
  ],
];

export class Engine extends DurableObject {
  // Reads a query in each way there is, and checks that they agree.
  read(query, ...params) {
    const { sql } = this.ctx.storage;
    const rows = sql.exec(query, ...params).toArray();
    assert.deepStrictEqual([...sql.exec(query, ...params)], rows);
    const cursor = sql.exec(query, ...params);
    const names = cursor.columnNames;
    const raw = [...cursor.raw()].map((values) => {
      const row = {};
      values.forEach((value, i) => (row[names[i]] = value));
      return row;
    });
    assert.deepStrictEqual(raw, rows);
    return rows;
  }

  values() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE v (id INTEGER PRIMARY KEY, value)');
    const blob = new Uint8Array([0, 1, 254, 255]).buffer;
    const big = new Uint8Array(70_000).fill(7).buffer;
    const values = [
      ...kTexts,
      0,
      -1,
      1.5,
      1e300,
      -0.1,
      2 ** 53,
      -(2 ** 53),
      null,
      blob,
      new ArrayBuffer(0),
      big,
    ];
    for (const value of values)
      sql.exec('INSERT INTO v (value) VALUES (?)', value);
    assert.deepStrictEqual(
      this.read('SELECT value FROM v ORDER BY id').map((row) => row.value),
      values
    );
    // One row at a time, so that every value is first in a batch.
    values.forEach((value, i) => {
      assert.deepStrictEqual(
        this.read('SELECT value FROM v WHERE id = ?', i + 1),
        [{ value }]
      );
    });
    assert.deepStrictEqual(
      this.read(
        "SELECT 9223372036854775807 AS max, char(0x1f600, 0, 65) AS text, x'' AS empty"
      ),
      [{ max: 2 ** 63, text: '\u{1f600}\0A', empty: new ArrayBuffer(0) }]
    );
  }

  manyRows() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE m (id INTEGER PRIMARY KEY, a, b, c)');
    for (let i = 0; i < 1000; i++) {
      sql.exec(
        'INSERT INTO m VALUES (?, ?, ?, ?)',
        i,
        kTexts[i % 8],
        i % 5 ? i / 3 : null,
        `row ${i}`.repeat(i % 4)
      );
    }
    for (const limit of [0, 1, 127, 128, 129, 255, 256, 257, 1000]) {
      const rows = this.read('SELECT * FROM m ORDER BY id LIMIT ?', limit);
      assert.strictEqual(rows.length, limit);
      rows.forEach((row, i) => {
        assert.deepStrictEqual(row, {
          id: i,
          a: kTexts[i % 8],
          b: i % 5 ? i / 3 : null,
          c: `row ${i}`.repeat(i % 4),
        });
      });
    }
    const cursor = sql.exec('SELECT * FROM m');
    cursor.next();
    assert.strictEqual(cursor.toArray().length, 999);
    assert.strictEqual(cursor.rowsRead, 1000);
    assert.deepStrictEqual(cursor.toArray(), []);
  }

  columnNames() {
    assert.deepStrictEqual(
      this.read('SELECT 1 AS a, 2 AS a, 3 AS "", 4 AS "1"'),
      [{ a: 2, '': 3, 1: 4 }]
    );
    const { sql } = this.ctx.storage;
    // raw() keeps the order, and both of the columns with the same name.
    const duplicates = sql.exec('SELECT 1 AS a, 2 AS a, 3 AS "", 4 AS "1"');
    assert.deepStrictEqual(duplicates.columnNames, ['a', 'a', '', '1']);
    assert.deepStrictEqual([...duplicates.raw()], [[1, 2, 3, 4]]);
    sql.exec('CREATE TABLE c (a)');
    sql.exec('INSERT INTO c VALUES (1)');
    assert.deepStrictEqual(this.read('SELECT * FROM c'), [{ a: 1 }]);
    // The cached statement has to notice its new column and renamed columns.
    sql.exec('ALTER TABLE c ADD COLUMN b DEFAULT 2');
    assert.deepStrictEqual(this.read('SELECT * FROM c'), [{ a: 1, b: 2 }]);
    sql.exec('ALTER TABLE c RENAME COLUMN b TO d');
    assert.deepStrictEqual(this.read('SELECT * FROM c'), [{ a: 1, d: 2 }]);

    // Setting a row property matching a non-writable inherited property on
    // Object.prototype must not throw in strict mode (matches C++ JsObject::set).
    Object.defineProperty(Object.prototype, 'roCol', {
      value: 1,
      writable: false,
      configurable: true,
    });
    try {
      const row = sql.exec('SELECT 2 AS roCol').one();
      assert.strictEqual(row.roCol, 1);
      const rows = sql.exec('SELECT 2 AS roCol').toArray();
      assert.strictEqual(rows[0].roCol, 1);
    } finally {
      Reflect.deleteProperty(Object.prototype, 'roCol');
    }

    // Done iterator result shape follows enable_fast_jsg_struct.
    const expectValueProp =
      Cloudflare.compatibilityFlags.enable_fast_jsg_struct === true;
    const empty = sql.exec('SELECT 1 WHERE 0');
    for (const done of [
      empty.next(),
      empty[Symbol.iterator]().next(),
      empty.raw().next(),
    ]) {
      assert.strictEqual(done.done, true);
      assert.strictEqual(Object.hasOwn(done, 'value'), expectValueProp);
    }
  }

  errorInTheMiddle() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE e (id INTEGER PRIMARY KEY, n INTEGER)');
    for (let i = 0; i < 300; i++) sql.exec('INSERT INTO e (n) VALUES (?)', i);
    sql.exec('UPDATE e SET n = -9223372036854775808 WHERE id = 200');
    const query = 'SELECT abs(n) AS n FROM e ORDER BY id';
    // The rows before the error can be read.
    const cursor = sql.exec(query);
    assert.strictEqual(cursor.next().value.n, 0);
    assert.throws(() => cursor.toArray(), /integer overflow/);
    let count = 0;
    assert.throws(() => {
      for (const { n } of sql.exec(query)) assert.strictEqual(n, count++);
    }, /integer overflow/);
    // Reading a row also gets the next one, so the last row before the error is lost.
    assert.strictEqual(count, 198);
    assert.strictEqual(this.read('SELECT count(*) AS n FROM e')[0].n, 300);
  }

  overlappingCursors() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE o (id INTEGER PRIMARY KEY, name)');
    for (let i = 0; i < 300; i++)
      sql.exec('INSERT INTO o (name) VALUES (?)', `name ${i}`);
    const query = 'SELECT name FROM o ORDER BY id';
    const [a, b] = [sql.exec(query), sql.exec(query)];
    assert.strictEqual(a.next().value.name, 'name 0');
    assert.strictEqual(b.toArray().length, 300);
    assert.strictEqual(a.next().value.name, 'name 1');
    assert.strictEqual(a.toArray()[0].name, 'name 2');
  }

  async keysAndValues() {
    const { storage } = this.ctx;
    // By UTF-8, U+FFFD comes before what is outside of the Basic Multilingual Plane.
    const keys = [
      '',
      'a',
      'a\0',
      'a\0b',
      'ab',
      'b'.repeat(24),
      'b'.repeat(25),
      'caf\u00e9',
      'z'.repeat(1025),
      '\u4f60',
      '\ufffd',
      '\u{1f600}',
    ];
    const value = (key) => ({ key, big: key.repeat(50), date: new Date(5) });
    const entries = keys.map((key) => [key, value(key)]);
    await storage.put(Object.fromEntries(entries));
    assert.deepStrictEqual([...(await storage.list())], entries);
    assert.deepStrictEqual([...storage.kv.list()], entries);
    assert.deepStrictEqual(
      [...(await storage.get([...keys].reverse().concat('missing')))],
      entries
    );
    for (const [key, expected] of entries) {
      assert.deepStrictEqual(await storage.get(key), expected);
      assert.deepStrictEqual(storage.kv.get(key), expected);
    }
    const range = { start: 'a\0', end: 'caf\u00e9', limit: 3 };
    assert.deepStrictEqual(
      [...(await storage.list(range)).keys()],
      keys.slice(2, 5)
    );
    assert.deepStrictEqual(
      [...(await storage.list({ ...range, reverse: true })).keys()],
      keys.slice(4, 7).reverse()
    );
    assert.deepStrictEqual(
      [...(await storage.list({ prefix: 'a', startAfter: 'a' })).keys()],
      keys.slice(2, 5)
    );
    assert.deepStrictEqual(
      [...(await storage.list({ prefix: '\u{1f600}' })).keys()],
      ['\u{1f600}']
    );

    assert.strictEqual(await storage.delete('a'), true);
    assert.strictEqual(storage.kv.delete('a'), false);
    assert.strictEqual(await storage.delete(['ab', 'a', '']), 2);
    assert.strictEqual(await storage.get('ab'), undefined);

    // More than any batch has, in number and in size.
    const many = {};
    for (let i = 0; i < 120; i++) many[`many ${1000 + i}`] = [i];
    await storage.put(many);
    storage.kv.put('many 1007', 'y'.repeat(50_000));
    const listed = await storage.list({ prefix: 'many ' });
    assert.strictEqual(listed.size, 120);
    assert.strictEqual(listed.get('many 1007').length, 50_000);
    assert.deepStrictEqual(listed.get('many 1119'), [119]);

    await assert.rejects(async () => storage.put('f', () => {}), {
      name: 'DataCloneError',
    });
    await assert.rejects(async () => storage.put({ good: 1, bad: () => {} }), {
      name: 'DataCloneError',
    });
    assert.strictEqual(await storage.get('good'), undefined);
    await assert.rejects(async () => storage.get(), TypeError);
    await assert.rejects(async () => storage.list({ limit: 0 }), TypeError);
    // Other types are converted to an integer.
    assert.strictEqual((await storage.list({ limit: 1.9 })).size, 1);
    assert.strictEqual((await storage.list({ limit: '2' })).size, 2);
    assert.throws(() => storage.kv.get(), TypeError);
  }

  // list() for many ranges, against what the order of UTF-8 says.
  async ranges() {
    const { storage } = this.ctx;
    // UTF-8, but with lone surrogates encoded like any other code point.
    const encode = (text) =>
      Buffer.concat(
        [...text].map((char) => {
          const code = char.codePointAt(0);
          return code >= 0xd800 && code < 0xe000
            ? Buffer.from([
                0xed,
                0x80 | ((code >> 6) & 0x3f),
                0x80 | (code & 0x3f),
              ])
            : Buffer.from(char);
        })
      );
    // Around each place where the next character is not the next code unit.
    const edges = [
      '',
      'a',
      'b',
      '\u007f',
      '\u0080',
      '\ud7ff',
      '\ud800',
      '\udbff',
      '\udc00',
      '\udfff',
      '\ue000',
      '\uffff',
      '\u{10000}',
      '\u{103ff}',
      '\u{10400}',
      '\u{10ffff}',
    ];
    const keys = [
      ...new Set(edges.flatMap((a) => edges.map((b) => a + b))),
    ].map((key) => {
      const bytes = encode(key);
      return {
        key,
        bytes,
        value: JSON.stringify(key),
        decoded: bytes.toString(),
      };
    });
    keys.sort((a, b) => Buffer.compare(a.bytes, b.bytes));
    // A lone surrogate doesn't come back in the key, so this looks at the values.
    for (const { key, value } of keys) storage.kv.put(key, value);

    const bounds = [undefined, 'a', '\ud7ff\ue000', '\udbff', '\u{103ff}b'];
    const prefixes = [undefined, ...edges, 'ab', 'a\u{10ffff}', '\ud800\udbff'];
    for (const prefix of prefixes) {
      const start = encode(prefix ?? '');
      const matching = keys.filter(({ bytes }) =>
        bytes.subarray(0, start.length).equals(start)
      );
      for (const from of bounds) {
        for (const end of bounds) {
          for (const startAfter of from === undefined
            ? [false]
            : [false, true]) {
            const first = encode((from ?? '') + (startAfter ? '\0' : ''));
            const last = end === undefined ? undefined : encode(end);
            const expected = matching.filter(
              ({ bytes }) =>
                Buffer.compare(bytes, first) >= 0 &&
                (last === undefined || Buffer.compare(bytes, last) < 0)
            );
            const options = {
              prefix,
              end,
              [startAfter ? 'startAfter' : 'start']: from,
            };
            const actual = [...(await storage.list(options)).values()];
            const what = JSON.stringify(options);
            // Different keys with lone surrogates can come back as the same one.
            const unique = [
              ...new Map(
                expected.map(({ decoded, value }) => [decoded, value])
              ).values(),
            ];
            assert.strictEqual(actual.join(), unique.join(), what);
            const reversed = storage.kv.list({ ...options, reverse: true });
            const values = [...reversed].map(([, value]) => value).reverse();
            assert.strictEqual(
              values.join(),
              expected.map(({ value }) => value).join(),
              what
            );
          }
        }
      }
    }
  }

  // The last time that an alarm can have.
  async lastAlarm() {
    const { storage } = this.ctx;
    const last = 9_223_372_036_854;
    await storage.setAlarm(last);
    assert.strictEqual(await storage.getAlarm(), last);
    await storage.sync();
    await storage.deleteAlarm();
    await assert.rejects(async () => storage.setAlarm(last + 1), {
      message: "This API doesn't support dates after 2189.",
    });
    assert.strictEqual(await storage.getAlarm(), null);
  }

  // Keys that differ only in what isn't Unicode are different keys.
  async loneSurrogates() {
    const { storage } = this.ctx;
    const keys = ['\ud800', '\udc00', '\ufffd', 'a\udbffb', '\u{1f600}'];
    await storage.put(Object.fromEntries(keys.map((key, i) => [key, i])));
    for (const [i, key] of keys.entries()) {
      assert.strictEqual(await storage.get(key), i);
      assert.strictEqual(storage.kv.get(key), i);
      assert.deepStrictEqual([...(await storage.get([key])).values()], [i]);
    }
    const lone = '\ufffd'.repeat(3);
    assert.deepStrictEqual(
      [...(await storage.get(['\ufffd', '\ud800', 'a\udbffb', '\u{1f600}']))],
      [
        [`a${lone}b`, 3],
        [lone, 0],
        ['\ufffd', 2],
        ['\u{1f600}', 4],
      ]
    );
    assert.strictEqual(await storage.delete(['\ud800', '\ud801']), 1);
    assert.strictEqual(await storage.get('\ud800'), undefined);
    assert.strictEqual(await storage.get('\ufffd'), 2);
    assert.strictEqual(await storage.get('\udc00'), 1);
  }

  // Serializing a value calls its getters, which can use the storage too.
  async gettersInValues() {
    const { storage } = this.ctx;
    const { kv, sql } = storage;
    const whileSerialized = (run) => ({
      get value() {
        run();
        return 1;
      },
    });
    const deleteAll = whileSerialized(() => void storage.deleteAll());

    kv.put('old', 1);
    await storage.put({ a: 'x'.repeat(5000), b: deleteAll, c: 3 });
    assert.deepStrictEqual(
      [...(await storage.list())].map(([key]) => key),
      ['a', 'b', 'c']
    );
    await storage.put('d', deleteAll);
    kv.put(
      'e',
      whileSerialized(() => kv.put('f', 1))
    );
    assert.deepStrictEqual(
      [...kv.list()].map(([key]) => key),
      ['d', 'e', 'f']
    );

    // One that ends the transaction leaves the rest of it nothing to write to.
    await storage.transaction(async (txn) => {
      const rollback = whileSerialized(() => txn.rollback());
      await assert.rejects(async () => txn.put('g', rollback), /rolled back/);
    });
    await storage.transaction(async (txn) => {
      const rollback = whileSerialized(() => txn.rollback());
      await assert.rejects(
        async () => txn.put({ g: 1, h: rollback }),
        /rolled/
      );
    });
    assert.strictEqual(kv.get('g'), undefined);
    assert.strictEqual(sql.exec('PRAGMA quick_check').one().quick_check, 'ok');
  }

  // As accessors(), with one that takes the database away.
  async deletingInAccessors() {
    const { storage } = this.ctx;
    const { sql } = storage;
    const fill = () => {
      sql.exec('CREATE TABLE a (id INTEGER PRIMARY KEY, name)');
      for (let i = 0; i < 300; i++)
        sql.exec('INSERT INTO a (name) VALUES (?)', i);
    };
    let deletions = 0;
    const accessor = {
      get() {
        return undefined;
      },
      set() {
        deletions++;
        void storage.deleteAll();
      },
      configurable: true,
    };
    const withAccessor = (target, name, run) => {
      fill();
      Object.defineProperty(target, name, accessor);
      try {
        return run();
      } finally {
        Reflect.deleteProperty(target, name);
        void storage.deleteAll();
      }
    };

    // Each statement is new, so the names of its columns aren't known.
    const raw = withAccessor(Array.prototype, 0, () =>
      sql.exec('SELECT id, name, 1 FROM a').raw().next()
    );
    assert.deepStrictEqual(raw.value, [1, 0, 1]);
    assert.strictEqual(deletions, 0);
    for (const method of ['toArray', 'next']) {
      const run = () => {
        const cursor = sql.exec(`SELECT id, name, '${method}' FROM a`);
        cursor[method]();
        return cursor.toArray();
      };
      // Whether the rows that are left can still be read is up to the implementation.
      try {
        withAccessor(Object.prototype, 'name', run);
      } catch (error) {
        assert.match(error.message, /database was deleted/);
      }
      assert.ok(deletions > 0);
      deletions = 0;
    }
    assert.strictEqual(sql.exec('PRAGMA quick_check').one().quick_check, 'ok');
  }

  // Values that are too large. There are so many of the first that copying all of
  // them before the check would take 4 GB.
  largeParameters() {
    const { sql } = this.ctx.storage;
    for (const [value, count] of [
      [new ArrayBuffer(43_000_000), 100],
      [new Uint8Array(9_000_000), 1],
      ['x'.repeat(9_000_000), 1],
      ['\u4f60'.repeat(3_000_000), 2],
    ]) {
      const placeholders = Array(count).fill('?').join(', ');
      const values = Array(count).fill(value);
      assert.throws(() => sql.exec(`SELECT ${placeholders}`, ...values), {
        name: 'Error',
        message: 'string or blob too big: SQLITE_TOOBIG',
      });
    }
    const largest = new Uint8Array(8 * 1024 * 1024 + 34);
    const { size } = sql.exec('SELECT length(?) AS size', largest).one();
    assert.strictEqual(size, largest.length);
    assert.strictEqual(sql.exec('SELECT 1 AS n').one().n, 1);
  }

  // What SQL may do.
  policy() {
    const { sql, kv } = this.ctx.storage;
    kv.put('key', 1);
    sql.exec('CREATE TABLE t (id INTEGER PRIMARY KEY, name)');
    const denied = /not authorized|prohibited|not allowed|transaction/;
    const allowed = [
      'SELECT abs(-1), lower(1), json(1), julianday(1), round(1)',
      "SELECT ABS(-1), json_extract('{}', '$')",
      'SELECT sum(id) OVER (ORDER BY id) FROM t',
      'WITH RECURSIVE n(i) AS (SELECT 1 UNION SELECT i + 1 FROM n WHERE i < 3) SELECT * FROM n',
      'CREATE VIRTUAL TABLE f USING fts5(body)',
      "CREATE VIRTUAL TABLE v USING fts5vocab(f, 'row')",
      'CREATE VIRTUAL TABLE r USING rtree(id, a, b)',
      'CREATE VIRTUAL TABLE r2 USING rtree_i32(id, a, b)',
      'CREATE INDEX i ON t (name)',
      'CREATE VIEW w AS SELECT * FROM t',
      'CREATE TRIGGER g AFTER INSERT ON t BEGIN SELECT 1; END',
      'ALTER TABLE t ADD COLUMN extra CHECK (extra IS NULL)',
      'ALTER TABLE t RENAME COLUMN extra TO other',
      'ALTER TABLE t DROP COLUMN other',
      'ALTER TABLE t RENAME TO u',
      'REINDEX',
      'ANALYZE',
      'DROP TRIGGER g',
      'DROP VIEW w',
      'DROP INDEX i',
      'DROP TABLE f',
      'PRAGMA table_list',
      'PRAGMA table_info(u)',
      'PRAGMA table_xinfo(u)',
      'PRAGMA index_list(u)',
      'PRAGMA foreign_key_list(u)',
      'PRAGMA foreign_key_check',
      'PRAGMA foreign_key_check(u)',
      'PRAGMA foreign_keys',
      'PRAGMA foreign_keys = ON',
      "PRAGMA foreign_keys = 'off'",
      'PRAGMA defer_foreign_keys = 1',
      'PRAGMA case_sensitive_like = false',
      'PRAGMA data_version',
      'PRAGMA page_size',
      'PRAGMA optimize',
      'PRAGMA optimize(2)',
      'PRAGMA quick_check',
      'PRAGMA quick_check(3)',
      'PRAGMA quick_check(u)',
    ];
    const refused = [
      'SELECT sqlite_version()',
      "SELECT sqlite_compileoption_used('x')",
      'SELECT sqlite_source_id()',
      'SELECT fts5_source_id()',
      'SELECT * FROM _cf_KV',
      'SELECT * FROM _CF_kv',
      'SELECT count(*) FROM u, _cf_KV',
      'INSERT INTO _cf_KV VALUES (1, 2)',
      'UPDATE _cf_KV SET value = 1',
      'DELETE FROM _cf_KV',
      'DROP TABLE _cf_KV',
      'CREATE TABLE _cf_mine (id)',
      'CREATE INDEX _cf_i ON u (name)',
      'CREATE INDEX i ON _cf_KV (value)',
      'CREATE VIEW _cf_w AS SELECT 1',
      'CREATE TRIGGER _cf_g AFTER INSERT ON u BEGIN SELECT 1; END',
      'CREATE TRIGGER g AFTER INSERT ON _cf_KV BEGIN SELECT 1; END',
      'ALTER TABLE u RENAME TO _cf_u',
      'ALTER TABLE _cf_KV RENAME TO u2',
      'CREATE VIRTUAL TABLE _cf_f USING fts5(body)',
      'CREATE VIRTUAL TABLE s USING dbstat',
      'CREATE TEMP TABLE x (id)',
      'CREATE TEMP VIEW x AS SELECT 1',
      "ATTACH 'other' AS other",
      'DETACH main',
      'VACUUM',
      'BEGIN',
      'COMMIT',
      'ROLLBACK',
      'SAVEPOINT s',
      'RELEASE s',
      'PRAGMA table_info(_cf_KV)',
      'PRAGMA index_list(_cf_KV)',
      'PRAGMA foreign_key_check(_cf_KV)',
      'PRAGMA quick_check(_cf_KV)',
      'PRAGMA table_info',
      'PRAGMA foreign_keys = maybe',
      'PRAGMA page_size = 512',
      'PRAGMA optimize(x)',
      'PRAGMA journal_mode',
      'PRAGMA journal_mode = DELETE',
      'PRAGMA writable_schema = 1',
      'PRAGMA integrity_check',
      'PRAGMA page_count',
      'PRAGMA function_list',
      'PRAGMA locking_mode = NORMAL',
      'PRAGMA wal_checkpoint',
    ];
    for (const query of allowed) sql.exec(query).toArray();
    for (const query of refused) {
      assert.throws(() => sql.exec(query).toArray(), denied, query);
    }

    // The limits of SQLite, each with the most that it allows.
    const limits = {
      'too many SQL variables': (n) => `SELECT ${Array(n).fill('?')}`,
      'too many columns in result set': (n) => `SELECT ${Array(n).fill(1)}`,
    };
    for (const [message, query] of Object.entries(limits)) {
      const values = query(1).includes('?') ? Array(100).fill(1) : [];
      sql.exec(query(100), ...values).toArray();
      assert.throws(() => sql.exec(query(101)), new RegExp(message));
    }
    const compound = (n) => Array(n).fill('SELECT 1').join(' UNION ALL ');
    sql.exec(compound(5)).toArray();
    assert.throws(() => sql.exec(compound(6)), /too many terms in compound/);
    sql.exec(`SELECT 1 LIKE '${'x'.repeat(50)}'`).toArray();
    assert.throws(
      () => sql.exec(`SELECT 1 LIKE '${'x'.repeat(51)}'`).toArray(),
      /LIKE or GLOB pattern too complex/
    );
  }

  async transactions() {
    const { storage } = this.ctx;
    const { sql } = storage;
    sql.exec('CREATE TABLE t (n)');
    const count = () => sql.exec('SELECT count(*) AS n FROM t').one().n;
    const insert = () => sql.exec('INSERT INTO t VALUES (1)');
    const fail = () => {
      throw new Error('undo');
    };

    insert();
    assert.throws(
      () =>
        storage.transactionSync(() => {
          insert();
          storage.kv.put('key', 1);
          assert.strictEqual(
            storage.transactionSync(() => (insert(), count())),
            3
          );
          fail();
        }),
      /undo/
    );
    assert.strictEqual(count(), 1);
    // The table that it was in is gone again too.
    assert.strictEqual(storage.kv.get('key'), undefined);

    await storage.transaction(async (txn) => {
      insert();
      await txn.put('key', 2);
      await assert.rejects(
        storage.transaction(async (inner) => {
          insert();
          await inner.put('key', 3);
          await inner.setAlarm(Date.now() + 1e6);
          assert.strictEqual(await inner.get('key'), 3);
          fail();
        }),
        /undo/
      );
      assert.strictEqual(await txn.get('key'), 2);
      assert.strictEqual(await txn.getAlarm(), null);
      await scheduler.wait(1);
    });
    assert.strictEqual(count(), 2);

    let escaped;
    await storage.transaction(async (txn) => {
      escaped = txn;
      insert();
      txn.rollback();
      await assert.rejects(async () => txn.get('key'), /rolled back/);
    });
    await assert.rejects(async () => escaped.get('key'), /rolled back/);
    assert.strictEqual(count(), 2);
    assert.throws(() => sql.exec('BEGIN'), /use the state.storage.transaction/);
    assert.throws(() => sql.exec('SAVEPOINT a'), /use the state.storage/);
    assert.throws(() => sql.exec('SELECT * FROM _cf_KV'), /SQLITE_AUTH/);
    await storage.sync();
  }

  // Code that runs while a transaction begins or ends can write too.
  async writesAroundTransactions() {
    const { storage } = this.ctx;
    const { sql } = storage;
    sql.exec('CREATE TABLE w (n)');
    const values = () => [...sql.exec('SELECT n FROM w').raw()].flat();

    // One in the middle of a transaction belongs to it.
    const opened = Promise.withResolvers();
    const written = Promise.withResolvers();
    const undone = storage.transaction(async (txn) => {
      opened.resolve();
      await written.promise;
      txn.rollback();
    });
    await opened.promise;
    sql.exec('INSERT INTO w VALUES (0)');
    written.resolve();
    await undone;
    assert.deepStrictEqual(values(), []);

    for (let delay = 0; delay < 12; delay++) {
      sql.exec('DELETE FROM w');
      const transaction = storage.transaction(async (txn) => {
        await txn.put('key', delay);
        txn.rollback();
      });
      for (let i = 0; i < delay; i++) await null;
      sql.exec('INSERT INTO w VALUES (1)');
      await transaction;
      await storage.sync();
      assert.strictEqual(await storage.get('key'), undefined);
      // Undone with the transaction, or not.
      const before = values();
      if (before.length > 0) assert.deepStrictEqual(before, [1]);
      await storage.transaction(async () => {
        sql.exec('INSERT INTO w VALUES (2)');
      });
      await storage.sync();
      assert.deepStrictEqual(values(), [...before, 2]);
    }
  }

  async deletingAll() {
    const { storage } = this.ctx;
    const { sql } = storage;
    // FTS5 has statements of its own.
    sql.exec("CREATE VIRTUAL TABLE f USING fts5(body, tokenize = 'porter')");
    for (let i = 0; i < 10; i++) {
      sql.exec('INSERT INTO f VALUES (?)', `searching ${i}`);
    }
    const query = 'SELECT body FROM f WHERE f MATCH ?';
    const cursor = sql.exec(query, 'search');
    cursor.next();
    await storage.put('key', 'value');
    await storage.deleteAll();
    assert.throws(() => cursor.toArray(), /database was deleted/);
    assert.throws(() => sql.exec(query, 'search'), /no such table: f/);
    assert.strictEqual(await storage.get('key'), undefined);
    sql.exec('CREATE TABLE f (body)');
    await storage.put('key', 'new');
    await storage.sync();
    assert.deepStrictEqual([...(await storage.list())], [['key', 'new']]);
  }

  // Statements stay compiled only up to a limit, which a cursor can outlast.
  manyStatements() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE n (id INTEGER PRIMARY KEY)');
    for (let i = 0; i < 200; i++) sql.exec('INSERT INTO n VALUES (?)', i);
    const cursor = sql.exec('SELECT id FROM n ORDER BY id');
    assert.strictEqual(cursor.next().value.id, 0);
    for (let i = 0; i < 300; i++) {
      const query = `SELECT ${i} AS i /* ${'x'.repeat(5000)} */`;
      assert.strictEqual(sql.exec(query).one().i, i);
    }
    assert.strictEqual(cursor.toArray().length, 199);
    assert.strictEqual(
      sql.exec('SELECT id FROM n ORDER BY id').toArray().length,
      200
    );
  }

  // An EXPLAIN is compiled each time it runs, but what comes before it must still run once.
  explainAfterStatements() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE t (n)');
    for (let i = 1; i <= 4; i++) {
      const rows = sql.exec(
        'INSERT INTO t VALUES (1); EXPLAIN SELECT * FROM t'
      );
      assert.ok(rows.toArray().length > 1);
      const { n } = sql.exec('SELECT count(*) AS n FROM t').one();
      assert.strictEqual(n, i);
      // So that the next EXPLAIN is of another schema.
      sql.exec(`ALTER TABLE t ADD COLUMN c${i}`);
      sql.exec(`ALTER TABLE t DROP COLUMN c${i}`);
    }
  }

  // The storage works whatever user code does to the built-ins.
  async patchedBuiltIns() {
    const { storage } = this.ctx;
    const { sql } = storage;
    const broken = () => {
      throw new Error('used a patched built-in');
    };
    const patches = [
      [Array.prototype, ['push', 'slice', 'sort', 'map', Symbol.iterator]],
      [Map.prototype, ['get', 'set', 'has', 'delete', 'forEach']],
      [Set.prototype, ['add', 'delete', 'forEach', 'clear']],
      [Object.getPrototypeOf(Uint8Array.prototype), ['set', 'slice']],
      [ArrayBuffer.prototype, ['slice']],
      [String.prototype, ['charCodeAt', 'slice']],
      [Function.prototype, ['call', 'apply', 'bind']],
      [Promise.prototype, ['then']],
    ];
    const originals = [];
    const rows = [];
    const promises = [];
    let kv, kvEntry;
    // Only the middle of its buffer is to be stored.
    const bytes = new Uint8Array([9, 1, 2, 3, 9]).subarray(1, 4);
    for (const [target, keys] of patches) {
      for (const key of keys) {
        originals[originals.length] = [target, key, target[key]];
      }
    }
    // From here until they are restored, this can't destructure or spread an array either.
    for (let i = 0; i < originals.length; i++) {
      Object.defineProperty(originals[i][0], originals[i][1], {
        value: broken,
      });
    }
    // ArrayBuffer.prototype.slice() looks this up, so the storage can't use that to copy a part of a
    // buffer.
    const { constructor } = ArrayBuffer.prototype;
    Object.defineProperty(ArrayBuffer.prototype, 'constructor', {
      get: broken,
      configurable: true,
    });
    try {
      sql.exec('CREATE TABLE p (id INTEGER PRIMARY KEY, name, bytes)');
      storage.transactionSync(() => {
        for (let i = 0; i < 200; i++) {
          sql.exec(
            'INSERT INTO p (name, bytes) VALUES (?, ?)',
            `name \u00e9 ${i}`,
            bytes
          );
        }
      });
      rows[0] = sql.exec('SELECT * FROM p').toArray();
      rows[1] = sql.exec('SELECT count(*) AS n FROM p').one();
      storage.kv.put('key', { a: 1 });
      promises[0] = storage.put('other', 2);
      promises[1] = storage.put({ x: 1, y: 2 });
      promises[2] = storage.delete('x');
      promises[3] = storage.get('other');
      promises[4] = storage.get(['key', 'y', 'none']);
      promises[5] = storage.list();
      kv = storage.kv.get('key');
      kvEntry = storage.kv.list().next().value;
    } finally {
      Object.defineProperty(ArrayBuffer.prototype, 'constructor', {
        value: constructor,
        writable: true,
      });
      for (let i = 0; i < originals.length; i++) {
        Object.defineProperty(originals[i][0], originals[i][1], {
          value: originals[i][2],
        });
      }
    }
    assert.strictEqual(rows[0].length, 200);
    assert.strictEqual(rows[0][199].name, 'name \u00e9 199');
    assert.deepStrictEqual(
      new Uint8Array(rows[0][199].bytes),
      new Uint8Array([1, 2, 3])
    );
    assert.strictEqual(rows[1].n, 200);
    assert.deepStrictEqual(kv, { a: 1 });
    assert.deepStrictEqual(kvEntry, ['key', { a: 1 }]);
    const all = [
      ['key', { a: 1 }],
      ['other', 2],
      ['y', 2],
    ];
    const results = await Promise.all(promises);
    assert.deepStrictEqual(results.slice(0, 4), [
      undefined,
      undefined,
      true,
      2,
    ]);
    assert.deepStrictEqual([...results[4]], [all[0], all[2]]);
    assert.deepStrictEqual([...results[5]], all);
    assert.deepStrictEqual([...storage.kv.list()], all);
  }

  // User code can call SQL with hardly any stack left. That may fail, but not break the database.
  outOfStack() {
    const { sql } = this.ctx.storage;
    sql.exec('CREATE TABLE s (id INTEGER PRIMARY KEY, name)');
    for (let i = 0; i < 200; i++)
      sql.exec('INSERT INTO s (name) VALUES (?)', `name ${i}`);
    // Tries at each depth as the stack unwinds, until there has been room enough for a while. So
    // the first tries that JavaScript has room to make leave next to nothing for SQLite.
    let [tries, successes] = [0, 0];
    // Checked at the end: with no stack left, anything that is called here can throw too.
    const errors = [];
    const attempt = () => {
      const n = ++tries;
      sql.exec(`SELECT name, ${n % 20} FROM s ORDER BY name DESC`).toArray();
      sql.exec('UPDATE s SET name = ? WHERE id = ?', `new ${n}`, n % 200);
      successes++;
    };
    // V8 compiles a function when it is first called, which takes much stack.
    for (let i = 0; i < 5; i++) attempt();
    [tries, successes] = [0, 0];
    const recurse = () => {
      try {
        recurse();
      } catch (e) {
        // The stack overflowed further in.
        errors[errors.length] = e;
      }
      if (successes < 20) {
        try {
          attempt();
        } catch (e) {
          errors[errors.length] = e;
        }
      }
    };
    recurse();
    assert.ok(errors.length > 0);
    for (const error of errors) {
      if (!(error instanceof RangeError)) throw error;
    }
    assert.strictEqual(successes, 20);
    assert.strictEqual(this.read('SELECT count(*) AS n FROM s')[0].n, 200);
  }

  // Buffers of the unusual kinds.
  buffers() {
    const { sql } = this.ctx.storage;
    const read = (value) => {
      const { v } = sql.exec('SELECT ? AS v', value).one();
      return v === null ? null : [...new Uint8Array(v)];
    };
    const shared = new SharedArrayBuffer(3);
    new Uint8Array(shared).set([1, 2, 3]);
    assert.deepStrictEqual(read(shared), [1, 2, 3]);
    assert.deepStrictEqual(read(new Uint8Array(shared, 1)), [2, 3]);
    assert.deepStrictEqual(read(new DataView(shared, 2)), [3]);

    // Detached buffers read as empty, or fail the query, after a long text was already converted.
    const text = 'x'.repeat(1_000_000);
    const results = new Set();
    for (let i = 0; i < 1200; i++) {
      const detached = new Uint8Array(8);
      structuredClone(detached.buffer, { transfer: [detached.buffer] });
      const value = i % 2 === 0 ? detached : detached.buffer;
      try {
        // typeof() for the long text, since length() would count its characters one by one.
        const query = 'SELECT typeof(?), length(?) AS n';
        results.add(sql.exec(query, text, value).one().n);
      } catch (e) {
        results.add(e.name);
      }
    }
    for (const result of results) {
      assert.ok(result === 0 || result === 'TypeError', `${result}`);
    }
  }

  // Accessors on the prototypes of arrays and objects see at most what the application gets anyway, and
  // can't change what a query returns by running another.
  async accessors() {
    const { storage } = this.ctx;
    const { sql } = storage;
    sql.exec('CREATE TABLE a (id INTEGER PRIMARY KEY, name)');
    for (let i = 0; i < 300; i++)
      sql.exec('INSERT INTO a (name) VALUES (?)', `name ${i}`);
    storage.kv.put('a', 1);
    storage.kv.put('b', 2);

    const seen = [];
    let inside = false;
    const see = (value) => {
      if (inside) return;
      inside = true;
      seen[seen.length] = value;
      sql.exec('SELECT 7 AS id, 8 AS name UNION ALL SELECT 9, 10').toArray();
      storage.kv.get('b');
      inside = false;
    };
    const indexes = [0, 1, 2, 3, 4, 5, 300];
    const run = async () => {
      const names = [];
      const cursor = sql.exec('SELECT id, name FROM a');
      for (let i = 0; i < 300; i++) names[i] = cursor.next().value.name;
      // The first of these is still open when the next starts.
      const open = sql.exec('SELECT name FROM a');
      const again = sql.exec('SELECT name FROM a');
      const raw = sql
        .exec('SELECT id, name FROM a WHERE id = ?', 5)
        .raw()
        .next().value;
      storage.transactionSync(() => sql.exec('UPDATE a SET name = name'));
      const batch = await storage.get(['a', 'b']);
      const list = await storage.list({ prefix: 'a', limit: 5 });
      await storage.put({ x: 1, y: 2 });
      return { names, first: again.next().value.name, raw, batch, list, open };
    };
    const expected = await run();
    let actual;
    for (const i of indexes) {
      Object.defineProperty(Array.prototype, i, {
        // Only what an array doesn't have of its own gets here.
        get() {
          see('get');
          return undefined;
        },
        set(value) {
          see(value);
          Object.defineProperty(this, i, {
            value,
            writable: true,
            enumerable: true,
            configurable: true,
          });
        },
        configurable: true,
      });
    }
    try {
      actual = await run();
    } finally {
      for (const i of indexes) Reflect.deleteProperty(Array.prototype, i);
    }
    assert.deepStrictEqual(actual.names, expected.names);
    assert.strictEqual(actual.first, expected.first);
    assert.deepStrictEqual(actual.raw, expected.raw);
    assert.deepStrictEqual([...actual.batch], [...expected.batch]);
    assert.deepStrictEqual([...actual.list], [...expected.list]);
    const checkSeen = () => {
      for (const value of seen) {
        assert.ok(
          typeof value !== 'object' || value === null,
          `saw ${Object.keys(Object(value))}`
        );
      }
    };
    checkSeen();

    // The same for a setter for the name of a column.
    Object.defineProperty(Object.prototype, 'id', {
      set: see,
      get: () => 'inherited',
      configurable: true,
    });
    try {
      actual = sql.exec('SELECT id, name FROM a').toArray();
    } finally {
      delete Object.prototype.id;
    }
    checkSeen();
    assert.deepStrictEqual(
      actual.map((row) => row.name),
      expected.names
    );

    // Closing the cursor from a column setter stops toArray() after that row.
    let closingCursor;
    Object.defineProperty(Object.prototype, 'id', {
      set() {
        closingCursor.close();
      },
      configurable: true,
    });
    try {
      closingCursor = sql.exec('SELECT id, name FROM a');
      assert.strictEqual(closingCursor.toArray().length, 1);
    } finally {
      delete Object.prototype.id;
    }
  }

  // A batch with a value that can't be stored stores nothing.
  async failedBatches() {
    const { storage } = this.ctx;
    const big = 'x'.repeat(2_000_000);
    for (let i = 0; i < 10; i++) {
      await assert.rejects(async () => storage.put({ big, bad: () => {} }), {
        name: 'DataCloneError',
      });
    }
    assert.strictEqual(await storage.get('big'), undefined);
  }

  // What the application can get at through the objects it is given.
  async reflection() {
    const { storage } = this.ctx;
    const cursor = storage.sql.exec('SELECT 1');
    const objects = { storage, cursor, sql: storage.sql, kv: storage.kv };
    objects.rows = cursor[Symbol.iterator]();
    objects.raw = cursor.raw();
    await storage.transaction(async (txn) => {
      objects.txn = txn;
    });
    for (const [name, object] of Object.entries(objects)) {
      const { constructor } = Object.getPrototypeOf(object);
      const keys = Reflect.ownKeys(constructor).sort();
      assert.deepStrictEqual(keys, ['length', 'name', 'prototype'], name);
      assert.throws(() => structuredClone(object), { name: 'DataCloneError' });
    }
    for (const iter of [objects.rows, objects.raw]) {
      const proto = Object.getPrototypeOf(iter);
      for (const bad of [null, undefined, 1, {}]) {
        assert.throws(() => proto.next.call(bad), /Illegal invocation/);
        assert.throws(
          () => proto[Symbol.iterator].call(bad),
          /Illegal invocation/
        );
      }
    }
  }

  async badArguments() {
    const { storage } = this.ctx;
    const show = (value) =>
      String(JSON.stringify(value instanceof Map ? [...value] : value));
    for (const [name, call, expected] of kArgumentCases) {
      let how = 'throws ';
      let result;
      try {
        const returned = call(storage);
        // With capture_async_api_throws, a method that would throw returns a promise that rejects.
        // The expectations are the same for both, so only without it is a rejection told apart.
        if (!Cloudflare.compatibilityFlags.capture_async_api_throws) {
          how = 'rejects with ';
        }
        result = `returns ${show(await returned)}`;
      } catch (error) {
        result = `${how}${error.name}: ${error.message}`;
      }
      assert.strictEqual(result, expected, name);
    }
  }

  // For setAlarm().
  alarm() {}
}

const run = (method) => ({
  async test(_, env) {
    await env.ns.get(env.ns.idFromName(method))[method]();
  },
});
export const values = run('values');
export const manyRows = run('manyRows');
export const columnNames = run('columnNames');
export const errorInTheMiddle = run('errorInTheMiddle');
export const overlappingCursors = run('overlappingCursors');
export const outOfStack = run('outOfStack');
export const keysAndValues = run('keysAndValues');
export const transactions = run('transactions');
export const writesAroundTransactions = run('writesAroundTransactions');
export const deletingAll = run('deletingAll');
export const manyStatements = run('manyStatements');
export const explainAfterStatements = run('explainAfterStatements');
export const patchedBuiltIns = run('patchedBuiltIns');
export const buffers = run('buffers');
export const ranges = run('ranges');
export const lastAlarm = run('lastAlarm');
export const loneSurrogates = run('loneSurrogates');
export const gettersInValues = run('gettersInValues');
export const deletingInAccessors = run('deletingInAccessors');
export const largeParameters = run('largeParameters');
export const policy = run('policy');
export const badArguments = run('badArguments');
export const accessors = run('accessors');
export const failedBatches = run('failedBatches');
export const reflection = run('reflection');
export default {};

// Bazel runs the cases in shards (`shard_count`). A shard runs every
// TEST_TOTAL_SHARDS-th case in name order, starting at its TEST_SHARD_INDEX-th;
// the others pass at once.
const shardCases = Object.entries(cases)
  .filter(([, value]) => typeof value?.test === 'function')
  .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
for (const [index, [, testCase]] of shardCases.entries()) {
  const runCase = testCase.test;
  testCase.test = async function (ctrl, env, ctx) {
    const shards = Number(env.TEST_TOTAL_SHARDS ?? 1);
    const shard = Number(env.TEST_SHARD_INDEX ?? 0);
    assert.ok(
      Number.isInteger(shards) &&
        shards >= 1 &&
        Number.isInteger(shard) &&
        shard >= 0 &&
        shard < shards,
      `invalid shard ${env.TEST_SHARD_INDEX}/${env.TEST_TOTAL_SHARDS}`
    );
    if (index % shards === shard) {
      await runCase.call(this, ctrl, env, ctx);
    }
  };
}
