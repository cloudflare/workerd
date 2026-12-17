# workerd.dev

The workerd website: a landing page at `/` and the docs at `/docs/`, built into
one `dist/` and served by one assets-only Worker.

- `landing/index.html`, `src/`: the landing (Vite, vanilla JavaScript).
- `docs-site/`: the docs (Astro with Nimbus). The pages are Markdown in
  `docs-site/content/docs/`; `docs-site/scripts/import-docs.mjs` turns them
  into the pages Nimbus reads.
- `artwork/use-cases/`: the generator for the use-case diagrams in
  `src/use-cases/` (see its README).

## Develop

Node 22.23.4 or newer (`.nvmrc` selects 24).

```sh
npm ci && npm --prefix docs-site ci
npm run dev           # landing on :5198/, docs on :5242/docs/
npm run build         # landing and docs merged into dist/ (scripts/build-site.mjs)
npm run serve         # dist/ as the Worker serves it, on :5250
npm test              # unit tests (tests/)
npm run check:grid    # layout on the column grid and 8px baseline, 400-1512px
npm run check:links   # crawl :5250, fail on any broken internal link
npm run check:docs    # nimbus-docs check
```

The build fails if anything but the landing and the docs reaches `dist/`
(`scripts/check-public.mjs`).

## Landing

From 1024px the landing is the 1512px design on 12 columns that narrow with the window
(text keeps its size, so browser zoom works), capped at 1512px;
below that it stacks. Open `/?grid` to see the column grid and the
baseline, and run `npm run check:grid` before committing layout work.

- The hero and Scalable drawings are generated in `src/cluster-art.js`.
- The counter files (`docs-site/content/examples/counter/`) are highlighted at build time
  with [@pierre/highlights](https://diffs.com/highlights)
  (`src/vite-plugin-highlight.js`), so no highlighter ships. Syntax colors are
  the code text shades in `src/tokens.css`; the docs use the same mapping
  (`docs-site/src/lib/shiki-two-tone.ts`).
- The social card `public/og-card.png` is rendered from `landing/og.html` by
  `node scripts/render-og.mjs` while the dev server runs. Re-render it after a
  change to the logo or the headline.

## Deploy

When a change to `site/` reaches `main` of github.com/cloudflare/workerd,
Cloudflare's internal CI runs `npm test` and `npm run build` on that `site/`,
then `wrangler deploy`. This uploads `dist/` to the assets-only Worker `workerd`
(`wrangler.jsonc`), which serves workerd.dev, workerd.org and workerd.run. A site change reaches `main` with the workerd
changes in the same merge, so the site and the runtime change at the same time.
Before a change merges, CI runs the tests and a dry-run deploy.
