// What the deployed site may hold: the landing and the docs, nothing else. The build prunes dist/ to this
// list (scripts/build-site.mjs), then this check fails on anything outside it, and on anything that must
// never be deployed even inside it: a brand guide (brand/index.html,
// BRAND.md), agent rules (AGENTS.md) and working notes (notes/).
// Also runs alone: node scripts/check-public.mjs [dir]
import { readdirSync, readFileSync } from 'node:fs';
import { basename, join } from 'node:path';
import { fileURLToPath } from 'node:url';

// Top-level entries of dist/. Landing: its page and Vite bundle plus the public/ files it loads.
// Docs (docs-site, Nimbus): pages, search, OG cards, agent files (llms.txt, index.md, .well-known).
export const SHIP = new Set([
  'index.html', 'assets', 'favicon.svg', 'fonts', 'brand',
  'figma-color', 'figma-landing',
  'og-card.png', 'docs', '_astro', '_nimbus', 'pagefind', 'og', 'og.png', '404.html', '_headers', '.well-known',
  'nimbus-api', 'index.md', 'llms.txt', 'llms-full.txt', 'robots.txt', 'sitemap.xml', 'sitemap-index.xml', 'sitemap-0.xml',
]);
// Per directory, the files the landing and the docs load, and their licenses.
export const SHIP_FILES = {
  fonts: new Set(['Geist-Variable.woff2', 'Geist-Italic-Variable.woff2', 'PaperMono-Regular.otf', 'OFL.txt']),
  brand: new Set(['cloudflare-logo-color.svg', 'LICENSE-octicons.txt']),
  'figma-color': new Set(['copy.svg']),
  'figma-landing': new Set(['wordmark.svg']),
};

const BANNED_FILES = new Set(['brand.md', 'agents.md', 'claude.md', 'agent.md']);
// A brand guide's page title and its footer source line.
const BANNED_TEXT = /brand specimen|BRAND\.md/i;

export function checkPublic(dir) {
  const problems = [];
  for (const name of readdirSync(dir)) if (!SHIP.has(name)) problems.push(`${name}: not the landing or the docs`);
  for (const [sub, keep] of Object.entries(SHIP_FILES)) {
    let names = [];
    try { names = readdirSync(join(dir, sub)); } catch {}
    for (const name of names) if (!keep.has(name)) problems.push(`${sub}/${name}: not loaded by the landing or the docs`);
  }
  for (const rel of readdirSync(dir, { recursive: true })) {
    if (rel.split('/').includes('notes')) problems.push(`${rel}: working notes`);
    else if (rel.startsWith('brand/') && rel.endsWith('.html')) problems.push(`${rel}: the brand guide page`);
    else if (BANNED_FILES.has(basename(rel).toLowerCase())) problems.push(`${rel}: agent rules or the brand guide`);
    else if (/\.(html|js|css|md|txt|json)$/.test(rel)) {
      let text;
      try { text = readFileSync(join(dir, rel), 'utf8'); } catch { continue; } // a directory
      if (BANNED_TEXT.test(text)) problems.push(`${rel}: contains the brand specimen`);
    }
  }
  return problems;
}

if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const dir = process.argv[2] ?? fileURLToPath(new URL('../dist', import.meta.url));
  const problems = checkPublic(dir);
  if (problems.length) {
    console.error(`dist/ may hold only the landing and the docs; these must not ship:\n  ${problems.join('\n  ')}`);
    process.exit(1);
  }
  console.log('check-public: dist/ holds only the landing and the docs (no brand guide, AGENTS.md or notes/)');
}
