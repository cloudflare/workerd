// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

// Turns the PIN and MISMATCH lines of a KV suite test log into EXPECTED
// table literals, one per test id, to paste into the test's module (see
// harness.js):
//
//   node src/tests/kv/pins-to-tables.mjs [options] <test.log> [<test id>...]
//
// With test ids, only their tables are printed. Records of one outcome and
// their requests are written with harness.js's resolved(), rejected() and
// threw(). Options:
//   --module <file.js>  writes the string constants that the module
//                       declares (`const NAME = '...';`) by name;
//   --overlay <name> --base <base test.log>
//                       prints, as `<id>:<name>` tables, only the entries
//                       that differ from the base log's, as for a
//                       `:legacy` overlay from a run of kv-cpp-legacy
//                       against one of kv-cpp.
// Format the module afterwards.

import { readFileSync } from 'node:fs';

const args = process.argv.slice(2);
const options = {};
while (args[0]?.startsWith('--')) options[args.shift().slice(2)] = args.shift();
const [logPath, ...ids] = args;
if (
  logPath === undefined ||
  (options.overlay === undefined) !== (options.base === undefined)
) {
  console.error(
    'usage: pins-to-tables.mjs [--module <file.js>] ' +
      '[--overlay <name> --base <base test.log>] <test.log> [<test id>...]'
  );
  process.exit(2);
}

function readTables(path) {
  const tables = new Map();
  for (const line of readFileSync(path, 'utf8').split('\n')) {
    const match = /(?:^|\s)(?:PIN|MISMATCH)\t([^\t]+)\t([^\t]+)\t(.*)$/.exec(
      line
    );
    if (match === null) continue;
    const [, id, name, json] = match;
    if (ids.length > 0 && !ids.includes(id)) continue;
    if (!tables.has(id)) tables.set(id, {});
    // The harness logs an undefined value as the bare token `undefined`.
    tables.get(id)[name] = json === 'undefined' ? undefined : JSON.parse(json);
  }
  return tables;
}

// The module's string constants, by value.
const constants = new Map();
if (options.module !== undefined) {
  const source = readFileSync(options.module, 'utf8');
  for (const [, name, literal] of source.matchAll(
    /^const ([A-Z][A-Z0-9_]*) =\s*('(?:[^'\\\n]|\\.)*'|"(?:[^"\\\n]|\\.)*");$/gm
  )) {
    constants.set(new Function(`return ${literal};`)(), name);
  }
}

function literal(value) {
  if (value === undefined) return 'undefined';
  if (typeof value === 'string') {
    return constants.get(value) ?? JSON.stringify(value);
  }
  if (Array.isArray(value)) return `[${value.map(literal).join(', ')}]`;
  if (value !== null && typeof value === 'object') {
    const keys = Object.keys(value).sort().join();
    for (const [key, helper] of [
      ['resolved', 'resolved'],
      ['rejected', 'rejected'],
      ['threw', 'threw'],
    ]) {
      const call = () =>
        `${helper}(${[value[key], ...value.requests].map(literal).join(', ')})`;
      if (keys === [key, 'requests'].sort().join()) return call();
      if (keys === [key, 'requests', 'unusedResponses'].sort().join()) {
        return `{ ...${call()}, unusedResponses: ${value.unusedResponses} }`;
      }
    }
    const entries = Object.entries(value).map(
      ([k, v]) => `${JSON.stringify(k)}: ${literal(v)}`
    );
    return `{ ${entries.join(', ')} }`;
  }
  return JSON.stringify(value);
}

const tables = readTables(logPath);
const base = options.base === undefined ? undefined : readTables(options.base);
for (const [id, table] of tables) {
  let entries = Object.entries(table);
  let tableId = id;
  if (base !== undefined) {
    const baseTable = base.get(id) ?? {};
    entries = entries.filter(
      ([name, v]) => JSON.stringify(v) !== JSON.stringify(baseTable[name])
    );
    tableId = `${id}:${options.overlay}`;
    if (entries.length === 0) continue;
  }
  const body = entries.map(
    ([name, v]) => `${JSON.stringify(name)}: ${literal(v)},`
  );
  console.log(`${JSON.stringify(tableId)}: {\n${body.join('\n')}\n},`);
}
