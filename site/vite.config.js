import { defineConfig } from 'vite';
import { fileURLToPath } from 'node:url';
import highlightPlugin from './src/vite-plugin-highlight.js';

// Dev only, to route as the build does (scripts/build-site.mjs): / serves the
// landing (landing/index.html), and the docs are a separate Astro dev server
// (docs-site, port 5242), so /docs/… and /llms.txt redirect there.
const devRoutes = {
  name: 'dev-routes',
  apply: 'serve',
  configureServer(server) {
    server.middlewares.use((req, res, next) => {
      if (/^\/(\?|$)/.test(req.url)) req.url = `/landing${req.url}`;
      if (!/^\/(docs(\/|$)|llms(-full)?\.txt$)/.test(req.url)) return next();
      res.writeHead(302, { Location: `http://127.0.0.1:5242${req.url}` }).end();
    });
  },
};

// The build ships only the landing (plus the docs, scripts/build-site.mjs).
// Any build input under brand/ is dropped, even if a merge adds one; scripts/check-public.mjs backs this up.
const publicInputs = input => Object.fromEntries(Object.entries(input).filter(([, path]) => !/\/brand\//.test(path)));

export default defineConfig({
  plugins: [highlightPlugin(), devRoutes],
  build: {
    rollupOptions: {
      input: publicInputs({
        landing: fileURLToPath(new URL('./landing/index.html',import.meta.url)),
      }),
    },
  },
});
