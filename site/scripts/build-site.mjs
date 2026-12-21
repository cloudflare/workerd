// One dist/ for one Worker: the landing (Vite) and the docs (Astro, docs-site/).
//   1. vite build                 -> dist/  (landing/index.html only)
//   2. docs-site: astro build     -> docs-site/dist/  (/docs/…, /llms.txt, /404.html, search)
//   3. merge docs-site/dist into dist/ (minus DROP_DOCS); a file both builds
//      write must be identical
//   4. / serves the landing: dist/landing/index.html moves to dist/index.html (no /landing/ route)
//   5. prune dist/ to what the landing and the docs load (SHIP in scripts/check-public.mjs): Vite copies
//      all of public/
//   6. scripts/check-public.mjs: fail on anything else, and on the brand guide, AGENTS.md or notes/
import { execSync } from 'node:child_process';
import { cpSync, existsSync, mkdirSync, readFileSync, readdirSync, renameSync, rmSync, statSync } from 'node:fs';
import { dirname, join, relative } from 'node:path';
import { fileURLToPath } from 'node:url';
import { SHIP, SHIP_FILES } from './check-public.mjs';

const root = fileURLToPath(new URL('..', import.meta.url));
const dist = join(root, 'dist');
const docsDist = join(root, 'docs-site/dist');
// docs-site/src/pages/index.astro is the docs project's landing stand-in, and
// its favicon is the docs one; the real landing owns both here.
const DROP_DOCS = new Set(['index.html', 'favicon.svg']);

const run = (cmd, cwd = root) => execSync(cmd, { cwd, stdio: 'inherit' });

run('npx vite build');
if (!existsSync(join(root, 'docs-site/node_modules'))) run('npm ci', join(root, 'docs-site'));
run('npm run build', join(root, 'docs-site'));


const clashes = [];
for (const rel of readdirSync(docsDist, { recursive: true })) {
  const from = join(docsDist, rel);
  if (statSync(from).isDirectory()) continue;
  const to = join(dist, rel);
  if (DROP_DOCS.has(rel)) continue;
  if (existsSync(to)) {
    if (!readFileSync(from).equals(readFileSync(to))) clashes.push(rel);
    continue;
  }
  mkdirSync(dirname(to), { recursive: true });
  cpSync(from, to);
}
if (clashes.length) {
  console.error(`landing and docs both write different files at: ${clashes.join(', ')}`);
  process.exit(1);
}

renameSync(join(dist, 'landing/index.html'), join(dist, 'index.html'));
rmSync(join(dist, 'landing'), { recursive: true });
for (const name of readdirSync(dist)) if (!SHIP.has(name)) rmSync(join(dist, name), { recursive: true });
for (const [sub, keep] of Object.entries(SHIP_FILES)) {
  for (const name of readdirSync(join(dist, sub))) if (!keep.has(name)) rmSync(join(dist, sub, name), { recursive: true });
}
run('node scripts/check-public.mjs');
console.log(`site: ${relative(root, dist)}/ = landing at /, docs at /docs/`);
