import './landing.css';
import { githubIcon, navLink } from './site-nav.js';
import { WRANGLER_JSON, INDEX_JS } from './code-samples.js';
import highlighted from 'virtual:highlighted-code';
import { heroCluster, scaleCluster } from './cluster-art.js';
import agents from './use-cases/durable-agents.svg?raw';
import realTime from './use-cases/real-time-applications.svg?raw';
import sharded from './use-cases/sharded-applications.svg?raw';

// The Octicons mark from site-nav.js, always visible (the nav copy is mobile-only).
const githubMark = githubIcon.replace('class="nav-label-mobile nav-github-icon"', 'class="github-mark"');

// The docs are served from this site (docs-site/, merged into dist/ by scripts/build-site.mjs).
const DOCS = '/docs/';
// A docs page path, with the slash the docs routes end in (no 307 hop): doc('services/kv#example').
const doc = path => { const [page, hash] = path.split('#'); return `${DOCS}${page}/${hash ? `#${hash}` : ''}`; };
const GITHUB = 'https://github.com/cloudflare/workerd';
const icon = (file, width, height) => `<img data-grid-exempt src="/figma-color/${file}.svg" alt="" width="${width}" height="${height}" style="--w:${width};--h:${height}" draggable="false">`;
const command = text => `<button class="install-command" type="button" data-copy="${text}" aria-label="Copy ${text}"><code><span aria-hidden="true">$ </span>${text}</code>${icon('copy',14,14)}<span class="copy-tip" role="status"></span></button>`;

const escapeHtml = text => text.replace(/&/g, '&amp;').replace(/</g, '&lt;').replace(/>/g, '&gt;');
// What a Durable Object is, then its properties, each as the docs state it
// (docs-site README, "Durable Objects and instances": "a small server with a
// name and a private SQLite database").
const DO_PROPERTIES = [
  ['Unique.', 'Exactly one exists for each name, so every request for that name reaches the same object.'],
  ['Durable.', 'It has its own SQLite database with synchronous reads and writes. The data outlives the process: on local disk, or in a cluster, in the object store bucket.'],
  ['Single-threaded.', 'Its code runs on one thread, so it is easy to reason about.'],
  ['Holds WebSockets.', 'Many clients connect to one object. It can hibernate with their sockets open and wake on the next message.'],
  ['Sleeps when idle.', 'After a while without work it leaves memory; the next request, from any instance in the cluster, wakes it.'],
];
// Each card's diagram (src/use-cases/, artwork/use-cases/build.py): an inline SVG, 640×360, with its own panel
// and dot grid, drawn in the orange family. Inline so its CSS animations run without repainting (in an <img>
// they repaint every frame); as drawn it is the still shown under reduced motion.
// Each card links to the docs' use-case list (the whole card is the link: landing.css .use-case h3 a::after).
const USE_CASES_DOC = '/docs/#what-do-you-build-with-durable-objects';
const USE_CASES = [
  ['Agents', agents, 'Each AI agent is one object with its memory, schedule, and inbox in its own SQLite database. An inactive agent costs almost nothing.'],
  ['Real-time', realTime,'A multiplayer game, a chat room, or a collaborative document is one object. No locks or message buses needed.'],
  ['Sharded apps', sharded,'Each user, tenant, or device gets its own object and database, so your application is sharded from the start.'],
];

// Up-right arrow.
const arrowIcon = cls => `<svg data-grid-exempt class="${cls}" viewBox="0 0 20 20" width="20" height="20" fill="none" aria-hidden="true"><path d="M7 5h9v9M5 16 15.5 5.5" stroke="currentColor" stroke-width="1.667" stroke-linecap="square"/></svg>`;
// Supported services, from the workerd.dev services table (workerd-dev branch use-cases-services, index.html).
// Since: R2 in v1.20261120.1; the Cache API, Secrets Store and rate limits in v1.20261121.1, all behind
// --experimental (src/workerd/server/cli/wrangler.rs on main, 2026-11-23). Those three have no docs page or
// example yet, so their rows link nowhere.
// [name, docs path, what it is, experimental, example]
const SERVICES = [
  ['Workers','workers','Stateless request handlers',false,'hello','workers#example'],
  ['Durable Objects','durable-objects','Single-threaded actors with durable storage',false,'counter','durable-objects#example'],
  ['Facets','durable-object-facets','Child objects inside a Durable Object',false,'facets','durable-object-facets#example'],
  ['KV','kv','Key-value store',true,'kv','kv#example'],
  ['Queues','queues','Message queue',true,'queues','queues#example'],
  ['D1','d1','SQL database',true,'d1','d1#example'],
  ['R2','r2','Object storage',true,'r2','r2#example'],
  ['Workflows','workflows','Durable multi-step execution',true,'workflow','workflows#example'],
  ['Cron Triggers','cron-triggers','Scheduled handlers',true,'cron','cron-triggers#example'],
  ['Static assets','static-assets','Files served from a directory',true,'static-assets','static-assets#example'],
  ['Cache API','','The caches API, kept on disk',true],
  ['Secrets Store','','Secrets read from the environment at start',true],
  ['Rate limits','','Request counters, kept in memory',true],
  ['Dynamic Workers','dynamic-workers','Workers loaded at runtime',true,'dynamic-worker-tails','dynamic-workers#example'],
  ['Python Workers','workers#python-workers','Workers written in Python',true,'python','workers#python-workers'],
];


// Highlighted runs (vite-plugin-highlight.js) as spans; landing.css colours the tok-* kinds it cares about.
const highlightedHtml = lines => lines.map(line => line.map(([text, kind]) => (kind ? `<span class="tok-${kind}">${escapeHtml(text)}</span>` : escapeHtml(text))).join('')).join('\n');
const codeFile = (id, name, code, lang) => `<figure class="code-file">
  <figcaption class="code-tab" data-grid="cells">${name}</figcaption>
  <div class="code-body"><pre id="${id}" tabindex="0" aria-label="${name}" style="--lines:${code.split('\n').length}"><code class="lang-${lang}">${highlightedHtml(highlighted[id === 'index-js' ? 'INDEX_JS' : 'WRANGLER_JSON'])}</code></pre><button class="code-copy" type="button" data-copy-target="${id}" aria-label="Copy ${name}">${icon('copy',14,14)}<span class="copy-tip" role="status"></span></button></div>
</figure>`;

document.querySelector('#app').innerHTML = `
  <div class="landing-wrap">
    <div class="landing-page" data-node-id="2276:15491">
      <header class="landing-header" data-grid="box">
        <a class="landing-brand" data-grid="text" href="/" aria-label="workerd home" data-node-id="2276:15624"><img src="/figma-landing/wordmark.svg" alt="" width="144" height="24" draggable="false"></a>
        <nav aria-label="Main navigation" data-node-id="2276:15493">
          ${navLink('<span class="nav-label-desktop">Documentation</span><span class="nav-label-mobile">Docs</span>', DOCS, { newTab: false })}
          ${navLink(`<span class="nav-label-desktop">Github</span>${githubIcon}`, GITHUB, { ariaLabel: 'GitHub' })}
          ${navLink('Releases', `${GITHUB}/releases`, { className: 'nav-releases' })}
        </nav>
      </header>
      <main>
        <section class="hero" data-grid="box" aria-labelledby="hero-title">
          <div class="hero-copy" data-grid="box">
            <h1 id="hero-title" data-grid="text" data-node-id="2276:15492">Self-hosted<br> Distributed<br> Durable Objects</h1>
            <p class="hero-intro" data-grid="text" data-node-id="2276:16005"><strong>workerd</strong> is the open source JavaScript runtime behind Cloudflare Workers. Run Workers and Durable Objects on your own machines, and point several at one object store bucket to form a cluster.</p>
            <div class="install" data-grid="box" data-node-id="2276:15672">
              ${command('npx workerd serve ./app/wrangler.json')}
              ${command('docker run -p 8787:8787 -v ./app:/app cloudflare/workerd --data-dir=/data')}
            </div>
          </div>
          <div class="hero-art dot-grid" data-grid="box">
            <figure class="architecture hero-schematic" data-grid-exempt>${heroCluster()}</figure>
          </div>
        </section>
        <section class="durable-object" data-grid="box" aria-labelledby="do-title" data-node-id="2276:15647">
          <div class="do-code" data-grid="cells">
            ${codeFile('wrangler-json', 'app/wrangler.json', WRANGLER_JSON, 'json')}
            ${codeFile('index-js', 'app/index.js', INDEX_JS, 'js')}
            <ol class="do-steps" data-grid="cells">
              <li>Run a command above, then <code>curl localhost:8787/alice</code>.</li>
              <li>workerd will soon support <code>worker.config.json</code>, the file of the <code>cf</code> command, in place of <code>wrangler.json</code>. <a href="${doc('limitations#upcoming-changes')}">Upcoming changes</a></li>
            </ol>
          </div>
          <div class="do-copy" data-grid="box">
            <h2 class="do-heading" id="do-title" data-grid="text" data-node-id="2276:15861">What is a Durable Object?</h2>
            <p class="do-sense" data-grid="text">A small named server that owns one piece of state: a user, a document or a chat room.</p>
            <ul class="do-props" data-grid="text" data-node-id="2276:15860">
              ${DO_PROPERTIES.map(([name, text]) => `<li><strong>${name}</strong> ${text}</li>`).join('')}
            </ul>
            <div class="do-actions" data-grid="text">
              <a class="button button-dark" href="${doc('services/durable-objects')}" data-node-id="2276:15497">Read the docs</a>
              <a class="button button-outline" href="${GITHUB}" data-node-id="2276:15499"><span>View source</span>${githubMark}</a>
            </div>
          </div>
        </section>
        <section class="use-cases" data-grid="box" aria-labelledby="use-cases-title">
          <h2 class="sr-only" id="use-cases-title">What you can build</h2>
          ${USE_CASES.map(([title, art, text]) => `<article class="use-case" data-grid="box">
            <div class="use-case-visual">${art.replace('<svg ', '<svg data-grid-exempt ')}</div>
            <div class="use-case-copy"><h3 data-grid="text"><a href="${USE_CASES_DOC}">${title}</a></h3><p data-grid="text">${text}</p></div>
          </article>`).join('')}
        </section>
        <section class="services" data-grid="box" aria-labelledby="services-title" data-node-id="2276:15558">
          <h2 id="services-title" data-grid="text" data-node-id="2276:15544">Supported services</h2>
          <table role="table" aria-labelledby="services-title">
            <thead role="rowgroup"><tr role="row"><th scope="col" role="columnheader" data-grid="box">Service</th><th scope="col" role="columnheader" data-grid="box">What it is</th><th scope="col" role="columnheader" data-grid="box">Status</th><th scope="col" role="columnheader" data-grid="box"><span class="sr-only">Example</span></th></tr></thead>
            <tbody role="rowgroup">
              ${SERVICES.map(([name, path, what, experimental, example, exampleHref]) => `<tr role="row">
                <th scope="row" role="rowheader">${path ? `<a href="${doc(`services/${path}`)}">${name}</a>` : name}</th>
                <td role="cell">${what}</td>
                <td role="cell">${experimental ? '<span class="status status-experimental">Experimental</span>' : '<span class="status">Supported</span>'}</td>
                <td class="services-example" role="cell">${example ? `<a href="${doc(`services/${exampleHref}`)}">examples/${example}${arrowIcon('example-arrow')}</a>` : ''}</td>
              </tr>`).join('')}
            </tbody>
          </table>
          <p class="services-missing" data-grid="text">Not supported: Workers AI, AI Search, Vectorize, Browser Rendering, Images, Stream, Email and Containers. <a href="${doc('cloudflare-compat#services')}">Full list</a></p>
        </section>
        <div class="scale" data-grid="box">
          <section class="scale-section" aria-labelledby="scale-title">
            <div class="scale-copy" data-grid="box">
              <h2 id="scale-title" data-grid="text" data-node-id="2276:16246">Scalable</h2>
              <p data-grid="text" data-node-id="2276:16247">Point several workerd processes at one object store bucket and they form a cluster. Each Durable Object has one leader at a time, any process can take a request for it, and when a leader dies another process picks its objects up from the bucket. The bucket is the coordinator: no membership protocol or consensus service. Clusters are experimental.</p>
            </div>
            <figure class="scale-figure dot-grid" data-grid="box" data-node-id="2276:16252">
              <div class="scale-drawing" aria-hidden="true" data-grid-exempt>${scaleCluster()}</div>
              <figcaption class="sr-only">Inside your infrastructure, three workerd instances, each on its own VM, take requests from outside and exchange frames with one object store bucket. Each Durable Object is one SQLite database; the bucket holds SQLite WALs and snapshots for tens of thousands of inactive objects.</figcaption>
            </figure>
          </section>
          <section class="cta" data-grid="box" aria-labelledby="cta-title" data-node-id="2279:16354">
            <h2 id="cta-title" data-grid="text" data-node-id="2276:15564">The open source runtime behind<br> Cloudflare Workers is yours…<br> what will you build?</h2>
            <a class="cta-action" data-grid="box" href="${DOCS}" data-node-id="2276:15581"><span>Read Our Documentation</span>${arrowIcon('cta-arrow')}</a>
          </section>
        </div>
      </main>
      <footer class="landing-footer" data-grid="box" data-node-id="2276:15586">
        <a class="landing-brand" data-grid="text" href="/" aria-label="workerd home"><img src="/figma-landing/wordmark.svg" alt="" width="96" height="16" draggable="false"></a>
        <nav data-grid="text" aria-label="Footer navigation" data-node-id="2276:15603">
          ${navLink('Source', GITHUB)}
          ${navLink('Releases', `${GITHUB}/releases`)}
          ${navLink('Documentation', DOCS, { newTab: false })}
          ${navLink('Security', `${GITHUB}/security/policy`)}
          ${navLink('Apache-2.0', `${GITHUB}/blob/main/LICENSE`)}
        </nav>
        <a class="cloudflare-brand" data-grid="end" href="https://www.cloudflare.com/" aria-label="Cloudflare" data-node-id="2276:15609"><img src="/brand/cloudflare-logo-color.svg" alt="" width="116" height="16" draggable="false"></a>
      </footer>
      <div class="grid-overlay" aria-hidden="true"><div class="cols">${'<span></span>'.repeat(12)}</div><div class="baseline"></div></div>
    </div>
  </div>
`;

// ?grid shows the column grid and the 8px baseline (styles: .grid-overlay).
if (new URLSearchParams(location.search).has('grid')) document.querySelector('.landing-page').dataset.showGrid = '';

document.querySelectorAll('[data-copy], [data-copy-target]').forEach(button => button.addEventListener('click', async () => {
  const tip = button.querySelector('.copy-tip');
  const source = button.dataset.copyTarget ? document.getElementById(button.dataset.copyTarget) : button.querySelector('code');
  try {
    await navigator.clipboard.writeText(button.dataset.copy ?? source.textContent);
    tip.textContent = 'Copied';
  } catch {
    const range = document.createRange();
    range.selectNodeContents(source);
    getSelection().removeAllRanges();
    getSelection().addRange(range);
    tip.textContent = 'Press ⌘C to copy';
  }
  setTimeout(() => { tip.textContent = ''; }, 2000);
}));
