import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import { PALETTE_FAMILIES, SHADES, CODE_SHADES, tokenVar } from '../src/palette.js';

const css = fs.readFileSync(new URL('../src/tokens.css', import.meta.url), 'utf8');
const prop = name => css.match(new RegExp(`${name}:\\s*([^;]+);`))?.[1].trim();

test('palette.js matches the brand tokens: orange only, every --wd-orange-<shade>', () => {
  assert.deepEqual(PALETTE_FAMILIES.map(f => f.id), prop('--wd-families').split(/\s+/));
  assert.deepEqual(SHADES, prop('--wd-shades').split(/\s+/));
  for (const f of PALETTE_FAMILIES) for (const shade of SHADES) assert.equal(prop(`--wd-${f.id}-${shade}`)?.toUpperCase(), f[shade], `--wd-${f.id}-${shade}`);
  for (const [id, hex] of Object.entries(CODE_SHADES)) assert.equal(prop(`--wd-${id}-code`)?.toUpperCase(), hex, id);
  assert.equal(tokenVar('#fea700'), 'var(--wd-orange-medium, #fea700)');
});

test('the code shades read at 4.5:1 on the code panel and on paper; the focus ring at 3:1', () => {
  const lum = hex => [1, 3, 5].map(i => parseInt(hex.slice(i, i + 2), 16) / 255)
    .map(c => (c <= 0.04045 ? c / 12.92 : ((c + 0.055) / 1.055) ** 2.4))
    .reduce((sum, c, i) => sum + c * [0.2126, 0.7152, 0.0722][i], 0);
  const ratio = (a, b) => (Math.max(lum(a), lum(b)) + 0.05) / (Math.min(lum(a), lum(b)) + 0.05);
  for (const ground of ['#f5f5f5', '#ffffff']) {
    for (const [id, hex] of Object.entries(CODE_SHADES)) assert.ok(ratio(hex, ground) >= 4.5, `${id} on ${ground}`);
    assert.ok(ratio(prop('--wd-focus'), ground) >= 3, ground);
  }
});
