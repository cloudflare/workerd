import test from 'node:test';
import assert from 'node:assert/strict';
import { highlightCode } from '../src/highlight-code.js';
import { WRANGLER_JSON, INDEX_JS } from '../src/code-samples.js';

test('highlighted runs rebuild the samples exactly; highlights never start or end on whitespace', () => {
  for (const [code, lang] of [[WRANGLER_JSON, 'json'], [INDEX_JS, 'js']]) {
    const lines = highlightCode(code, lang);
    assert.equal(lines.map(line => line.map(([text]) => text).join('')).join('\n'), code);
    for (const [text, kind] of lines.flat()) if (kind) assert.match(text, /^\S(.*\S)?$/s, `${lang} ${kind} "${text}"`);
  }
  const kinds = new Set(highlightCode(INDEX_JS, 'js').flat().map(([, kind]) => kind));
  for (const kind of ['string', 'type', 'function', 'number']) assert.ok(kinds.has(kind), kind);
  assert.ok(highlightCode(WRANGLER_JSON, 'json').flat().some(([text, kind]) => text === '"main"' && kind === 'property'));
});
