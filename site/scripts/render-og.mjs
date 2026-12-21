// Renders landing/og.html to public/og-card.png (1200x630 at 2x), the
// landing's og:image. Needs the dev server: npm run dev:landing.
// Usage: node scripts/render-og.mjs [base URL, default http://localhost:5198]
import { chromium } from 'playwright-core';
import { fileURLToPath } from 'node:url';

const base = process.argv[2] ?? 'http://localhost:5198';
const browser = await chromium.launch({ channel: 'chrome' }).catch(() => chromium.launch());
const page = await browser.newPage({ viewport: { width: 1200, height: 630 }, deviceScaleFactor: 2 });
await page.goto(`${base}/landing/og.html`, { waitUntil: 'networkidle' });
await page.evaluate(() => document.fonts.ready);
await page.screenshot({ path: fileURLToPath(new URL('../public/og-card.png', import.meta.url)) });
await browser.close();
