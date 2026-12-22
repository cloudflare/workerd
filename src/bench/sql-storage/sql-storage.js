// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// `storage.sql` of a Durable Object. Every case is one RPC to the object, which does the number of
// operations that the case's name gives, so that the RPC's own cost is spread over them.

import { DurableObject } from 'cloudflare:workers';

const ROWS = 10_000;
const kInsert = 'INSERT INTO t (id, name, score) VALUES (?, ?, ?)';

export class SqlStorageBench extends DurableObject {
  setUp() {
    const { sql } = this.ctx.storage;
    sql.exec(`
      CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, score REAL);
      CREATE TABLE wide (id INTEGER PRIMARY KEY, body TEXT);
      CREATE TABLE sink (id INTEGER PRIMARY KEY, name TEXT, score REAL);
      CREATE VIRTUAL TABLE docs USING fts5(body)`);
    for (let i = 0; i < ROWS; i++) sql.exec(kInsert, i, `name of ${i}`, i / 7);
    const body = 'lorem ipsum '.repeat(170);
    // About 20 MB, ten times SQLite's page cache.
    for (let i = 0; i < ROWS; i++) {
      sql.exec('INSERT INTO wide VALUES (?, ?)', i, body);
    }
    for (let i = 0; i < 1000; i++) {
      sql.exec('INSERT INTO docs VALUES (?)', `word${i} ${body.slice(0, 200)}`);
    }
  }

  selectOne(n) {
    for (let i = 0; i < n; i++) this.ctx.storage.sql.exec('SELECT 1').one();
  }
  point(n) {
    const { sql } = this.ctx.storage;
    for (let i = 0; i < n; i++) {
      sql.exec('SELECT * FROM t WHERE id = ?', (i * 7919) % ROWS).one();
    }
  }
  prepare(n) {
    for (let i = 0; i < n; i++) {
      this.ctx.storage.sql
        .exec(`SELECT id + ${Math.random()} FROM t WHERE id = 5`)
        .one();
    }
  }
  insert(n) {
    const { sql } = this.ctx.storage;
    for (let i = 0; i < n; i++) {
      sql.exec('INSERT INTO sink (name, score) VALUES (?, ?)', 'a name', i / 3);
    }
  }
  clearSink() {
    this.ctx.storage.sql.exec('DELETE FROM sink');
  }
  toArray(n) {
    return this.ctx.storage.sql.exec('SELECT * FROM t LIMIT ?', n).toArray()
      .length;
  }
  iterate(n) {
    let count = 0;
    for (const row of this.ctx.storage.sql.exec('SELECT * FROM t LIMIT ?', n)) {
      count += row.id;
    }
    return count;
  }
  raw(n) {
    let count = 0;
    for (const row of this.ctx.storage.sql
      .exec('SELECT * FROM t LIMIT ?', n)
      .raw()) {
      count += row.length;
    }
    return count;
  }
  aggregate(n) {
    return this.ctx.storage.sql
      .exec('SELECT sum(score * 2 + id) AS s FROM (SELECT * FROM t LIMIT ?)', n)
      .one().s;
  }
  sort(n) {
    return this.ctx.storage.sql
      .exec(
        'SELECT name FROM (SELECT * FROM t LIMIT ?) ORDER BY name DESC LIMIT 5',
        n
      )
      .toArray().length;
  }
  readPages(n) {
    return this.ctx.storage.sql
      .exec(
        'SELECT sum(length(body)) AS s FROM (SELECT * FROM wide LIMIT ?)',
        n
      )
      .one().s;
  }
  wideText(n) {
    return this.ctx.storage.sql
      .exec('SELECT body FROM wide LIMIT ?', n)
      .toArray().length;
  }
  search(n) {
    let found = 0;
    for (let i = 0; i < n; i++) {
      found += this.ctx.storage.sql
        .exec('SELECT rowid FROM docs WHERE docs MATCH ?', `word${i % 1000}`)
        .toArray().length;
    }
    return found;
  }
}

const kCases = [
  ['selectOne', 1000],
  ['point', 1000],
  ['prepare', 200],
  ['insert', 1000],
  ['toArray', ROWS],
  ['iterate', ROWS],
  ['raw', ROWS],
  ['aggregate', ROWS],
  ['sort', ROWS],
  ['readPages', ROWS],
  ['wideText', 1000],
  ['search', 200],
];

export default {
  async bench(b, env) {
    const stub = env.ns.get(env.ns.idFromName('bench'));
    await stub.setUp();
    for (const [method, n] of kCases) {
      b.run(
        `${method} x${n}`,
        async () => {
          b.blackBox(await stub[method](n));
        },
        method === 'insert' ? { teardown: () => stub.clearSink() } : undefined
      );
    }
    // A commit of its own per write.
    b.run('insert + commit', async () => {
      await stub.insert(1);
    });
  },
};
