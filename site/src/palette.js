// The workerd palette: the orange family, light / medium / dark, as src/tokens.css defines it
// (--wd-orange-<light|medium|dark>, --wd-families). Scripts and tests need the values without a browser, so
// they are repeated here; tests/palette.test.js keeps this file equal to tokens.css.
export const PALETTE_FAMILIES = [
  { id: 'orange', light: '#FFD581', medium: '#FEA700', dark: '#F46021' },
];
export const SHADES = ['light', 'medium', 'dark'];
// Code text shades (--wd-<family>-code), syntax highlighting only: the one place colours outside orange appear.
export const CODE_SHADES = { green: '#1F7E48', blue: '#2268E1', orange: '#B34F29', red: '#CF312A' };

const TOKENS = new Map([
  ['#1F1F1F', '--wd-ink'],
  ...PALETTE_FAMILIES.flatMap(f => SHADES.map(shade => [f[shade], `--wd-${f.id}-${shade}`])),
]);
/** A palette color as its token, `var(--wd-<family>-<shade>, #hex)`. Other values pass through. */
export const tokenVar = hex => (TOKENS.has(hex.toUpperCase()) ? `var(${TOKENS.get(hex.toUpperCase())}, ${hex})` : hex);
