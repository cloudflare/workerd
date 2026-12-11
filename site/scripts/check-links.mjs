// Crawls the built site and fails on any internal link, asset or #fragment that doesn't resolve.
// Usage: npm run check:links [-- --url http://127.0.0.1:5250] [-- --cookie CF_Authorization=<token>]
// Serve dist/ first (npm run build && npm run serve). HTML pages load in headless Chrome, because the landing
// renders its links in JavaScript; every request a page makes must succeed too. Text and Markdown files
// (llms.txt, index.md, prompt.md) are scanned for links. https://workerd.dev/… links (canonical URLs, llms.txt)
// are checked against this site, since it is what workerd.dev will serve.
import { chromium } from 'playwright-core';

const args = process.argv.slice(2);
const opt = name => { const i = args.indexOf(`--${name}`); return i < 0 ? undefined : args[i + 1]; };
const base = new URL(opt('url') ?? 'http://127.0.0.1:5250');
const cookie = opt('cookie');
const ALIASES = ['https://workerd.dev'];
const START = ['/', '/docs/', '/llms.txt', '/docs/llms.txt', '/docs/agent-setup/prompt.md', '/404.html'];

// Internal URL (path + search, no hash) for an href on page `from`, or null when it's external.
function internal(href, from) {
  let url;
  try { url = new URL(href, from); } catch { return null; }
  for (const alias of ALIASES) if (url.href.startsWith(`${alias}/`) || url.href === alias) url = new URL(url.href.slice(alias.length) || '/', base);
  if (!/^https?:$/.test(url.protocol) || url.origin !== base.origin) return null;
  return url;
}

const browser = await (async () => { try { return await chromium.launch({ channel: 'chrome' }); } catch { return chromium.launch(); } })();
const context = await browser.newContext();
if (cookie) {
  const [name, ...rest] = cookie.split('=');
  await context.addCookies([{ name, value: rest.join('='), domain: base.hostname, path: '/', secure: base.protocol === 'https:' }]);
}
const headers = cookie ? { cookie } : {};

const queue = [...START.map(p => ({ url: new URL(p, base), from: '(start)' }))];
const seen = new Set();
const ids = new Map(); // page path -> Set of element ids
const fragments = []; // [path, hash, from]
const problems = [];
let pages = 0, files = 0;

while (queue.length) {
  const { url, from } = queue.shift();
  const key = url.pathname + url.search;
  if (seen.has(key)) continue;
  seen.add(key);
  const isHtml = !/\.[a-z0-9]+$/i.test(url.pathname) || url.pathname.endsWith('.html');
  if (!isHtml) {
    const res = await fetch(url, { headers, redirect: 'follow' });
    files++;
    if (!res.ok) { problems.push(`${res.status} ${key} (linked from ${from})`); continue; }
    if (/\.(txt|md)$/.test(url.pathname)) {
      const text = await res.text();
      for (const [, href] of text.matchAll(/\]\(([^)\s]+)\)|(?<![(\w])(https?:\/\/[^\s)>"'`]+)/g).map(m => [m[0], m[1] ?? m[2]])) {
        const next = internal(href.replace(/[.,;]$/, ''), url);
        if (next) queue.push({ url: next, from: key });
      }
    }
    continue;
  }
  const page = await context.newPage();
  const failed = [];
  page.on('response', res => { if (res.status() >= 400 && internal(res.url(), base)) failed.push(`${res.status()} ${new URL(res.url()).pathname}`); });
  page.on('requestfailed', req => { if (internal(req.url(), base) && !/ERR_ABORTED/.test(req.failure()?.errorText ?? '')) failed.push(`${req.failure()?.errorText} ${new URL(req.url()).pathname}`); });
  const res = await page.goto(url.href, { waitUntil: 'networkidle' });
  pages++;
  const expect404 = url.pathname === '/404.html';
  if (!res || (res.status() >= 400 && !expect404)) { problems.push(`${res?.status()} ${key} (linked from ${from})`); await page.close(); continue; }
  const finalPath = new URL(page.url()).pathname;
  const found = await page.evaluate(() => ({
    ids: [...document.querySelectorAll('[id]')].map(e => e.id).concat([...document.querySelectorAll('a[name]')].map(e => e.name)),
    links: [...document.querySelectorAll('a[href], link[href], script[src], img[src], source[src], source[srcset], img[data-art], source[data-art]')]
      .map(e => e.getAttribute('href') ?? e.getAttribute('src') ?? e.getAttribute('data-art') ?? e.getAttribute('srcset')),
  }));
  ids.set(finalPath, new Set(found.ids));
  for (const f of failed) problems.push(`${f} (requested by ${key})`);
  for (const href of found.links) {
    const next = internal(href, page.url());
    if (!next) continue;
    if (next.hash.length > 1) fragments.push([next.pathname, decodeURIComponent(next.hash.slice(1)), key]);
    next.hash = '';
    queue.push({ url: next, from: key });
  }
  await page.close();
}
await browser.close();

// Fragments: a link to /docs/kv#x needs id="x" on /docs/kv/ (after the trailing-slash redirect).
for (const [path, hash, from] of fragments) {
  const target = ids.get(path) ?? ids.get(path.endsWith('/') ? path : `${path}/`);
  if (target && !target.has(hash)) problems.push(`#${hash} missing on ${path} (linked from ${from})`);
}

const unique = [...new Set(problems)];
console.log(`${pages} pages, ${files} files, ${fragments.length} fragment links checked on ${base.origin}`);
if (unique.length) {
  console.error(`${unique.length} broken:\n  ${unique.join('\n  ')}`);
  process.exit(1);
}
console.log('no broken internal links');
