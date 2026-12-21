#!/usr/bin/env node
// Grid check for /landing/ (Figma 2276:15491). Loads the page in headless Chrome at each width and fails if
//   - any laid-out box's top or bottom (so also its height) is off the 8px baseline, or
//   - any column-aligned edge ([data-grid] elements, the page rules, the grid-art cell step) is off the column grid.
// Lengths are measured in design px (CSS px / --wd-u), so the scaled desktop frame is checked on its own grid.
//
// Usage: npm run check:grid [-- --url http://127.0.0.1:5220/landing/] [-- --widths 400,1512] [-- --no-sweep]
// After the listed widths it sweeps 400–1512 every 8px (--sweep-step) with the DOM checks.
//
// What counts as a box: every element under .landing-page whose display is not inline/contents/none, except
//   - [data-grid-exempt] subtrees: artwork inside a panel (bands, isometric figure, icons),
//   - SVG internals, .sr-only text,
//   - children of a link or button (labels and icons centred inside a control; the control itself is checked).
// Column-aligned edges: [data-grid] elements. data-grid="box": left and right edges on a column line or a
// column line ± inset. data-grid="text": left edge on a column line or a column line + inset. data-grid="end":
// right edge only (right-aligned logos). data-grid="cells": both edges on the grid-art cell lines.
// It also fails if
//   - any box that hides overflow is too small for its content, any box or text line sits outside its band,
//     any text line runs past the bottom of its block, or two bands overlap, or
//   - any of the above happens once every horizontal scroller shows a scrollbar, or
//   - a painted grid-art rule misses its cell line, or a vertical edge painted just above or below an art
//     misses the art rule it meets (pixel check at device pixel ratio 2), or
//   - a diagram point meant to sit on a dot (svg[data-dot-points]: plane corners, line ends, box corners) misses
//     its panel's dot grid, or the drawing's scale differs from the dots' (every width, the sweep included).
import { chromium } from 'playwright-core';
import { createServer } from 'vite';
import { fileURLToPath } from 'node:url';
import { inflateSync } from 'node:zlib';

const args = process.argv.slice(2);
const arg = name => { const i = args.indexOf(`--${name}`); return i >= 0 ? args[i + 1] : undefined; };
const widths = (arg('widths') ?? '400,600,900,1200,1512').split(',').map(Number);
const TOLERANCE = 0.5; // design px; layout rounds to 1/64 CSS px, so scaled frames drift a little

let server;
let url = arg('url');
if (!url) {
  server = await createServer({ root: fileURLToPath(new URL('..', import.meta.url)), logLevel: 'silent', server: { host: '127.0.0.1', port: 0 } });
  await server.listen();
  url = `${server.resolvedUrls.local[0]}landing/`;
}

async function launch() {
  try { return await chromium.launch({ channel: 'chrome' }); } catch { return chromium.launch(); }
}

function measure({ tolerance, BAND_SELECTOR }) {
  const page = document.querySelector('.landing-page');
  const style = getComputedStyle(page);
  const u = parseFloat(style.getPropertyValue('--wd-u'));
  // Token values are calc() strings; resolve them by laying out a probe inside the frame.
  const probe = document.createElement('div');
  probe.style.cssText = 'position:absolute;visibility:hidden;height:0';
  page.append(probe);
  const resolve = value => { probe.style.width = value; return probe.getBoundingClientRect().width / u; };
  const margin = resolve('var(--wd-grid-margin)');
  const inset = resolve('var(--wd-grid-inset)');
  probe.remove();
  const columns = parseInt(style.getPropertyValue('--wd-grid-columns'), 10);
  const origin = page.getBoundingClientRect();
  // In a scaled frame every calc() length rounds down to Chrome's 1/64px layout unit, and over a page of nested
  // boxes that adds up to ~0.5 design px (0.3 CSS px at u 0.62). Allow up to one device pixel, the smallest
  // visible step; at u 1 that is the same 0.5 design px.
  tolerance = Math.max(tolerance, 1 / (devicePixelRatio * u));
  const width = origin.width / u;
  const col = (width - 2 * margin) / columns;
  const lines = Array.from({ length: columns + 1 }, (_, i) => margin + i * col);
  const near = (value, targets) => targets.some(t => Math.abs(value - t) <= tolerance);
  const offBaseline = value => { const r = value % 8; return Math.min(r, 8 - r) > tolerance; };
  const name = el => {
    const id = el.id ? `#${el.id}` : '';
    const cls = typeof el.className === 'string' && el.className.trim() ? `.${el.className.trim().split(/\s+/).join('.')}` : '';
    const node = el.dataset?.nodeId ? ` [${el.dataset.nodeId}]` : '';
    return `${el.tagName.toLowerCase()}${id}${cls}${node}`;
  };
  const failures = [];
  let boxes = 0, edges = 0;
  for (const el of page.querySelectorAll('*')) {
    if (el.closest('[data-grid-exempt], .sr-only, .grid-overlay')) continue;
    if (el.ownerSVGElement) continue;
    if (el.parentElement?.closest('a, button') && el.parentElement.closest('.landing-page')) continue;
    const cs = getComputedStyle(el);
    if (['inline', 'contents', 'none'].includes(cs.display) || cs.position === 'fixed') continue;
    const r = el.getBoundingClientRect();
    if (!r.width && !r.height) continue;
    boxes++;
    const top = (r.top - origin.top) / u, bottom = (r.bottom - origin.top) / u;
    if (offBaseline(top) || offBaseline(bottom)) failures.push(`baseline: ${name(el)} top ${top.toFixed(2)} bottom ${bottom.toFixed(2)} (height ${(bottom - top).toFixed(2)})`);
    const kind = el.dataset?.grid;
    if (kind === 'cells') {
      // Inside grid art: both edges on the art's cell lines (column / --wd-art-cells).
      edges++;
      const art = el.parentElement.closest('[data-grid]').getBoundingClientRect();
      const cell = col / parseFloat(style.getPropertyValue('--wd-art-cells'));
      const offCell = x => { const n = ((x - art.left) / u) / cell; return Math.abs(n - Math.round(n)) * cell > tolerance; };
      if (offCell(r.left) || offCell(r.right)) failures.push(`column: ${name(el)} left ${((r.left - origin.left) / u).toFixed(2)} right ${((r.right - origin.left) / u).toFixed(2)} off the ${cell.toFixed(2)} art cells`);
    } else if (kind) {
      edges++;
      const left = (r.left - origin.left) / u, right = (r.right - origin.left) / u;
      const leftOk = kind === 'end' || near(left, lines) || near(left, lines.map(x => x + inset)) || (kind === 'box' && near(left, lines.map(x => x - inset)));
      const rightOk = kind === 'text' || near(right, lines) || near(right, lines.map(x => x - inset)) || near(right, lines.map(x => x + inset));
      if (!leftOk || !rightOk) failures.push(`column: ${name(el)} left ${left.toFixed(2)} right ${right.toFixed(2)} (columns every ${col.toFixed(2)} from ${margin}, inset ${inset})`);
    }
  }
  // Page rules: the ::before/::after hairlines sit on the outer column lines.
  for (const pseudo of ['::before', '::after']) {
    const ps = getComputedStyle(page, pseudo);
    const x = pseudo === '::before' ? parseFloat(ps.left) / u : width - parseFloat(ps.right) / u;
    edges++;
    if (!near(x, [margin, width - margin])) failures.push(`column: page rule ${pseudo} at ${x.toFixed(2)}`);
  }
  // Grid-art rules repeat every column / --wd-art-cells.
  const cells = parseFloat(style.getPropertyValue('--wd-art-cells'));
  for (const el of page.querySelectorAll('.band-rules')) {
    const art = el.getBoundingClientRect();
    for (const rule of el.children) {
      const x = (rule.getBoundingClientRect().left - art.left) / u;
      if (x > art.width / u) break;
      edges++;
      const n = x / (col / cells);
      if (Math.abs(n - Math.round(n)) * (col / cells) > tolerance) failures.push(`column: ${name(el)} rule at ${x.toFixed(2)} off the ${(col / cells).toFixed(2)} cells`);
    }
  }
  // Clipping: a box that hides overflow must fit its content (horizontal scrollers and
  // ellipsis truncation are allowed, since both are deliberate and reachable; so is data-clip="cover").
  let clipChecks = 0;
  for (const el of page.querySelectorAll('*')) {
    if (el.closest('[data-grid-exempt], .sr-only, .grid-overlay') || el.ownerSVGElement) continue;
    const cs = getComputedStyle(el);
    // data-clip="cover": the box crops a full-bleed frame on purpose (the hero architecture figure).
    if (el.dataset.clip === 'cover') continue;
    // data-clip="swap": a one-line box that hides its next label below the line on purpose (Start Building
    // Today); its height is exempt, but every label must still fit across it.
    if (cs.overflowY !== 'visible' && el.dataset.clip !== 'swap') {
      clipChecks++;
      // The bottom padding may hold a horizontal scrollbar; content past the padding is clipped.
      if (el.scrollHeight - parseFloat(cs.paddingBottom) > el.clientHeight + 1) failures.push(`clip: ${name(el)} content ${(el.scrollHeight / u).toFixed(1)} tall in a ${(el.clientHeight / u).toFixed(1)} box`);
    }
    if (['hidden', 'clip'].includes(cs.overflowX) && cs.textOverflow !== 'ellipsis') {
      clipChecks++;
      if (el.scrollWidth > el.clientWidth + 1) failures.push(`clip: ${name(el)} content ${(el.scrollWidth / u).toFixed(1)} wide in a ${(el.clientWidth / u).toFixed(1)} box`);
    }
  }
  // Sections: each band holds all of its boxes and text, and bands never overlap.
  const bands = [...page.querySelectorAll(BAND_SELECTOR)];
  const range = document.createRange();
  bands.forEach((band, i) => {
    const br = band.getBoundingClientRect();
    const next = bands[i + 1]?.getBoundingClientRect();
    if (next && br.bottom > next.top + tolerance * u) failures.push(`overlap: ${name(band)} bottom ${((br.bottom - origin.top) / u).toFixed(1)} runs into ${name(bands[i + 1])} at ${((next.top - origin.top) / u).toFixed(1)}`);
    const past = (r, what) => { clipChecks++; if (r.height && (r.bottom > br.bottom + tolerance * u || r.top < br.top - tolerance * u)) failures.push(`overflow: ${what} at ${((r.top - origin.top) / u).toFixed(1)}–${((r.bottom - origin.top) / u).toFixed(1)} outside ${name(band)} (${((br.top - origin.top) / u).toFixed(1)}–${((br.bottom - origin.top) / u).toFixed(1)})`); };
    for (const el of band.querySelectorAll('*')) {
      if (el.closest('[data-grid-exempt], .sr-only, .grid-overlay') || el.ownerSVGElement) continue;
      if (getComputedStyle(el).display === 'none') continue;
      past(el.getBoundingClientRect(), name(el));
    }
    const walker = document.createTreeWalker(band, NodeFilter.SHOW_TEXT);
    for (let t = walker.nextNode(); t; t = walker.nextNode()) {
      if (!t.data.trim() || t.parentElement.closest('[data-grid-exempt], .sr-only, svg')) continue;
      range.selectNodeContents(t);
      // Text must also stay inside its block parent (a line box past the bottom is clipped or overlaps).
      let block = t.parentElement;
      while (block && getComputedStyle(block).display.startsWith('inline')) block = block.parentElement;
      const pr = block.getBoundingClientRect();
      // A text rect is the font's content area, which can be taller than the line; allow the half-leading.
      const line = parseFloat(getComputedStyle(t.parentElement).lineHeight) || 0;
      for (const r of range.getClientRects()) {
        const slack = Math.max(0, (r.height - line) / 2) + tolerance * u;
        if (r.bottom > br.bottom + slack || r.top < br.top - slack) past(r, `text "${t.data.trim().slice(0, 30)}"`);
        if (r.bottom > pr.bottom + slack) failures.push(`overflow: text "${t.data.trim().slice(0, 30)}" bottom ${((r.bottom - origin.top) / u).toFixed(1)} below ${name(block)} ${((pr.bottom - origin.top) / u).toFixed(1)}`);
      }
    }
  });
  return { u, columns, col, boxes, edges, clipChecks, height: origin.height / u, failures };
}

// Every band of the page, top to bottom (one row of the column grid each).
const BAND_SELECTOR = ':scope > .landing-header, :scope > main > *, :scope > .landing-footer';

// Pixel pass: find the painted grid-art rules and the vertical edges painted just above and
// below each art. Layout can put a box on a line while the paint misses it (a border drawn on
// the other side of the line, or a tiled background rounding its tile), so read the pixels.
async function checkArtPaint(page, tolerance) {
  const arts = await page.evaluate(() => [...document.querySelectorAll('.band-rules')].map((el, i) => { el.dataset.artIndex = i; return i; }));
  const failures = [];
  let edges = 0;
  await page.addStyleTag({ content: '.hero-bands,.divider-bands{visibility:hidden!important}' });
  for (const i of arts) {
    const info = await page.evaluate(i => {
      const el = document.querySelector(`[data-art-index="${i}"]`);
      const pageEl = document.querySelector('.landing-page');
      const style = getComputedStyle(pageEl);
      const u = parseFloat(style.getPropertyValue('--wd-u'));
      const probe = document.createElement('div');
      probe.style.cssText = 'position:absolute;visibility:hidden;height:0;width:var(--wd-grid-margin)';
      pageEl.append(probe);
      const margin = probe.getBoundingClientRect().width;
      probe.style.width = 'var(--rule)';
      const rule = probe.getBoundingClientRect().width;
      probe.remove();
      const columns = parseInt(style.getPropertyValue('--wd-grid-columns'), 10);
      const o = pageEl.getBoundingClientRect();
      const cell = (o.width - 2 * margin) / columns / parseFloat(style.getPropertyValue('--wd-art-cells'));
      const r = el.getBoundingClientRect();
      return { name: el.parentElement.className.split(' ')[0], u, top: r.top + scrollY, bottom: r.bottom + scrollY, left: r.left, right: r.right, origin: o.left + margin, cell, rule };
    }, i);
    const dpr = await page.evaluate(() => devicePixelRatio);
    // y in page px: scroll it to the middle of the viewport, then grab one row.
    const row = async y => {
      const at = await page.evaluate(y => { scrollTo(0, y - innerHeight / 2); return y - scrollY; }, y);
      const png = await page.screenshot({ clip: { x: 0, y: Math.floor(at), width: Math.round(await page.evaluate(() => innerWidth)), height: 1 }, scale: "device" });
      return darkRuns(png, dpr);
    };
    const inArt = x => x > info.left + 2 && x < info.right - 2;
    // Paint lands on device pixels: a scaled hairline snaps to 1 or 2 of them, so allow one device pixel.
    const limit = Math.max(tolerance * info.u, 1 / dpr);
    const rules = (await row(info.top + 3 * info.u)).filter(r => r.narrow && inArt(r.x));
    for (const x of rules.map(r => r.x)) {
      edges++;
      // A rule starts on its line and is info.rule wide, so its centre sits half a rule past the line.
      const n = (x - info.rule / 2 - info.origin) / info.cell;
      const miss = Math.abs(n - Math.round(n)) * info.cell;
      if (miss > limit) failures.push(`paint: ${info.name} rule at ${(x / info.u).toFixed(2)} is ${(miss / info.u).toFixed(2)} off its line (${info.cell / info.u} cells)`);
    }
    for (const [where, y] of [['above', info.top - 2 * info.u], ['below', info.bottom + 2 * info.u]]) {
      if (y < 0) continue;
      const runs = await row(y);
      for (const { x } of runs.filter(r => r.narrow && inArt(r.x))) {
        edges++;
        const near = rules.reduce((a, r) => Math.min(a, Math.abs(r.x - x)), Infinity);
        if (near > limit) failures.push(`paint: vertical edge ${where} the ${info.name} art at ${(x / info.u).toFixed(2)} misses the nearest rule by ${(near / info.u).toFixed(2)}`);
      }
    }
  }
  return { edges, failures };
}

// Centres (css px) of dark runs along the first device-pixel row of a PNG; narrow runs are hairlines.
function darkRuns(png, dpr) {
  const { width, data } = decodePng(png);
  const runs = [];
  let x = 0;
  const dark = i => 255 - (data[i * 4] * 0.3 + data[i * 4 + 1] * 0.59 + data[i * 4 + 2] * 0.11);
  while (x < width) {
    if (dark(x) > 60) {
      let sum = 0, moment = 0, start = x;
      while (x < width && dark(x) > 60) { sum += dark(x); moment += dark(x) * x; x++; }
      runs.push({ x: (moment / sum + 0.5) / dpr, narrow: x - start <= Math.ceil(2 * dpr) });
    } else x++;
  }
  return runs;
}

// Minimal PNG decoder for Chrome screenshots (8-bit RGB/RGBA, no interlace).
function decodePng(buf) {
  let pos = 8, width = 0, height = 0, channels = 4;
  const idat = [];
  while (pos < buf.length) {
    const len = buf.readUInt32BE(pos), type = buf.toString('ascii', pos + 4, pos + 8);
    if (type === 'IHDR') { width = buf.readUInt32BE(pos + 8); height = buf.readUInt32BE(pos + 12); channels = buf[pos + 17] === 2 ? 3 : 4; }
    if (type === 'IDAT') idat.push(buf.subarray(pos + 8, pos + 8 + len));
    pos += len + 12;
  }
  const raw = inflateSync(Buffer.concat(idat));
  const stride = width * channels, out = Buffer.alloc(width * height * 4);
  let prev = Buffer.alloc(stride);
  for (let y = 0; y < height; y++) {
    const f = raw[y * (stride + 1)], line = Buffer.from(raw.subarray(y * (stride + 1) + 1, (y + 1) * (stride + 1)));
    for (let i = 0; i < stride; i++) {
      const a = i >= channels ? line[i - channels] : 0, b = prev[i], c = i >= channels ? prev[i - channels] : 0;
      const p = a + b - c, pa = Math.abs(p - a), pb = Math.abs(p - b), pc = Math.abs(p - c);
      line[i] = (line[i] + [0, a, b, (a + b) >> 1, pa <= pb && pa <= pc ? a : pb <= pc ? b : c][f]) & 255;
    }
    for (let x = 0; x < width; x++) for (let k = 0; k < 4; k++) out[(y * width + x) * 4 + k] = k < channels ? line[x * channels + k] : 255;
    prev = line;
  }
  return { width, height, data: out };
}

// Closure pass: every Scalable diagram grid (.scale-grid) is closed on all four sides. Reads the grid's
// outermost device pixels on each side (the box border at the top, left and right; the closing row rule at
// the bottom) and wants ink along the whole edge: grey and dark, so a dark cell colour doesn't count.
async function checkGridClosure(page, dpr) {
  const grids = await page.evaluate(() => [...document.querySelectorAll('.scale-grid')].map((g, i) => {
    g.dataset.closureIndex = i;
    const r = g.getBoundingClientRect();
    return { i, x: r.left + scrollX, y: r.top + scrollY, w: r.width, h: r.height, node: g.dataset.node ?? 'bucket' };
  }));
  const failures = [];
  for (const g of grids) {
    if (!g.w || !g.h) continue;
    // Screenshot clips round fractional origins, so clip whole CSS px around the grid and find its
    // outermost device rows and columns inside. Each edge looks one device px either side: in scaled frames
    // Chrome snaps the grid and its rules to whole device px (the sweep's one-device-pixel tolerance).
    const cx = Math.floor(g.x) - 1, cy = Math.floor(g.y) - 1;
    const png = decodePng(await page.screenshot({ clip: { x: cx, y: cy, width: Math.ceil(g.x + g.w) + 1 - cx, height: Math.ceil(g.y + g.h) + 1 - cy }, fullPage: true }));
    const left = Math.ceil((g.x - cx) * dpr - 0.01), right = Math.floor((g.x + g.w - cx) * dpr + 0.01) - 1;
    const top = Math.ceil((g.y - cy) * dpr - 0.01), bottom = Math.floor((g.y + g.h - cy) * dpr + 0.01) - 1;
    const inky = (x, y) => { const k = (y * png.width + x) * 4, [r, gg, b] = [png.data[k], png.data[k + 1], png.data[k + 2]]; return Math.max(r, gg, b) - Math.min(r, gg, b) < 40 && (r + gg + b) / 3 < 170; };
    const span = (a, b) => Array.from({ length: b - a + 1 }, (_, k) => a + k);
    const sides = {
      top: span(left, right).map(x => [top - 1, top, top + 1].some(y => inky(x, y))),
      bottom: span(left, right).map(x => [bottom + 1, bottom, bottom - 1].some(y => inky(x, y))),
      left: span(top, bottom).map(y => [left - 1, left, left + 1].some(x => inky(x, y))),
      right: span(top, bottom).map(y => [right + 1, right, right - 1].some(x => inky(x, y))),
    };
    for (const [side, px] of Object.entries(sides)) {
      const open = px.slice(2, -2).filter(v => !v).length;
      if (open > 0) failures.push(`closure: ${g.node === 'bucket' ? 'bucket' : `node ${g.node}`} grid open along its ${side} edge (${open} of ${px.length - 4} device px without ink)`);
    }
  }
  return { grids: grids.length, failures };
}

// Dot alignment: each svg[data-dot-points] lists drawing points that must land on its .dot-grid panel's dots
// (8 + 16k panel units from the panel's top left; the dot pitch is the panel's background-size).
function checkDots(tolerance) {
  const failures = [];
  let points = 0;
  for (const svg of document.querySelectorAll('svg[data-dot-points]')) {
    const panel = svg.closest('.dot-grid'), rect = panel.getBoundingClientRect();
    const du = parseFloat(getComputedStyle(panel).backgroundSize) / 16, m = svg.getScreenCTM();
    const name = panel.classList[0];
    if (Math.abs(m.a / du - 1) > 0.001) failures.push(`dots: ${name} drawing scale ${m.a.toFixed(4)} px/unit, dots ${du.toFixed(4)}`);
    for (const pair of svg.dataset.dotPoints.split(' ')) {
      const [x, y] = pair.split(',').map(Number);
      const off = [(m.a * x + m.e - rect.left) / du, (m.d * y + m.f - rect.top) / du].map(v => ((v - 8) % 16 + 16) % 16);
      points++;
      if (off.some(v => Math.min(v, 16 - v) > tolerance)) failures.push(`dots: ${name} point ${x},${y} is ${off.map(v => Math.min(v, 16 - v).toFixed(2)).join(', ')} units off a dot`);
    }
  }
  return { points, failures };
}

const browser = await launch();
let failed = false;
for (const width of widths) {
  // dpr 2: hairlines and their rounding as on a Retina screen.
  const page = await browser.newPage({ viewport: { width, height: 900 }, deviceScaleFactor: 2 });
  await page.goto(url, { waitUntil: 'networkidle' });
  await page.evaluate(() => document.fonts.ready);
  const result = await page.evaluate(measure, { tolerance: TOLERANCE, BAND_SELECTOR });
  // Again with every horizontal scroller showing a classic scrollbar (a mouse attached, or a window a few
  // px narrower): the scrollbar must not grow its box off the baseline or push content out of a band.
  const scrolled = await page.evaluate(() => {
    const els = [...document.querySelectorAll('.landing-page *')].filter(el => getComputedStyle(el).overflowX === 'auto');
    for (const el of els) el.style.overflowX = 'scroll';
    return els.length;
  });
  const withBars = await page.evaluate(measure, { tolerance: TOLERANCE, BAND_SELECTOR });
  await page.evaluate(() => { for (const el of document.querySelectorAll('.landing-page [style*="overflow-x"]')) el.style.overflowX = ''; });
  result.failures.push(...withBars.failures.filter(f => !result.failures.includes(f)).map(f => `with scrollbars on ${scrolled} scrollers: ${f}`));
  const paint = await checkArtPaint(page, TOLERANCE);
  result.failures.push(...paint.failures);
  const closure = await checkGridClosure(page, 2);
  result.failures.push(...closure.failures);
  const dots = await page.evaluate(checkDots, 0.05);
  result.failures.push(...dots.failures);
  const status = result.failures.length ? 'FAIL' : 'pass';
  console.log(`${status} ${width}px: ${result.columns} columns of ${result.col.toFixed(1)}, u ${result.u.toFixed(4)}, ${result.boxes} boxes, ${result.edges} column edges, ${paint.edges} painted edges, ${closure.grids} closed grids, ${dots.points} dot points and ${result.clipChecks} clip checks, page ${result.height.toFixed(1)} tall`);
  for (const f of result.failures.slice(0, 40)) console.log(`  ${f}`);
  if (result.failures.length > 40) console.log(`  … ${result.failures.length - 40} more`);
  failed ||= result.failures.length > 0;
  await page.close();
}
// Sweep: the scaled frame and text wrapping change at every width, and a bug can live between the widths above
// (the Durable Object notes were clipped at 51 of 204 widths from 901 to 1512, none of them listed). Resize one
// page every 8px and run the DOM checks; the pixel pass stays on the listed widths.
if (!args.includes('--no-sweep')) {
  const step = Number(arg('sweep-step') ?? 8);
  const page = await browser.newPage({ viewport: { width: 400, height: 900 }, deviceScaleFactor: 2 });
  await page.goto(url, { waitUntil: 'networkidle' });
  await page.evaluate(() => document.fonts.ready);
  const bad = [];
  let count = 0;
  for (let width = 400; width <= 1512; width += step) {
    if (widths.includes(width)) continue;
    count++;
    await page.setViewportSize({ width, height: 900 });
    const { failures } = await page.evaluate(measure, { tolerance: TOLERANCE, BAND_SELECTOR });
    failures.push(...(await page.evaluate(checkDots, 0.05)).failures);
    if (failures.length) bad.push({ width, failures });
  }
  console.log(`${bad.length ? 'FAIL' : 'pass'} sweep 400–1512px every ${step}px: ${count} widths, ${bad.length} failing`);
  for (const { width, failures } of bad.slice(0, 8)) console.log(`  ${width}px: ${failures.length} failures, first: ${failures[0]}`);
  if (bad.length > 8) console.log(`  … ${bad.length - 8} more widths: ${bad.slice(8).map(b => b.width).join(', ')}`);
  failed ||= bad.length > 0;
  await page.close();
}
await browser.close();
await server?.close();
process.exit(failed ? 1 : 0);
