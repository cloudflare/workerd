import test from 'node:test';
import assert from 'node:assert/strict';
import { highlightCode } from '../src/highlight-code.js';
import { readFileSync } from 'node:fs';

const counter = new URL('../docs-site/content/examples/counter/', import.meta.url);
const INDEX_JS = readFileSync(new URL('index.js', counter), 'utf8').trimEnd();
const CONFIG_JSON = readFileSync(new URL('cloudflare.config.json', counter), 'utf8').trimEnd();

test('highlighted runs rebuild the samples exactly; highlights never start or end on whitespace', () => {
  for (const [code, lang] of [[CONFIG_JSON, 'json'], [INDEX_JS, 'js']]) {
    const lines = highlightCode(code, lang);
    assert.equal(lines.map(line => line.map(([text]) => text).join('')).join('\n'), code);
    for (const [text, kind] of lines.flat()) if (kind) assert.match(text, /^\S(.*\S)?$/s, `${lang} ${kind} "${text}"`);
  }
  const kinds = new Set(highlightCode(INDEX_JS, 'js').flat().map(([, kind]) => kind));
  for (const kind of ['string', 'type', 'function', 'number']) assert.ok(kinds.has(kind), kind);
  assert.ok(highlightCode(CONFIG_JSON, 'json').flat().some(([text, kind]) => text === '"entrypoint"' && kind === 'property'));
});
