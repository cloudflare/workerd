// npm run dev: the landing (Vite, http://127.0.0.1:5198/) and the docs
// (Astro, http://127.0.0.1:5242/docs/) side by side. Vite sends /docs/… and
// /llms.txt on to Astro (vite.config.js), so the landing's docs links work;
// the docs' Home link lands on the Astro stand-in at 5242/, not the landing.
// For the real one-site routing, use npm run build && npm run serve.
import { spawn, spawnSync } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('..', import.meta.url));
const docsDir = `${root}docs-site`;
// Astro 7 may detach into a background server (it does under coding agents),
// so its process ending is not the end of the session; Vite's is.
const docs = spawn('npm', ['run', 'dev'], { cwd: docsDir, stdio: 'inherit' });
const landing = spawn('npx', ['vite', '--host', '127.0.0.1', '--port', '5198'], { cwd: root, stdio: 'inherit' });
const stop = () => { landing.kill('SIGTERM'); docs.kill('SIGTERM'); };
process.on('SIGINT', stop);
process.on('SIGTERM', stop);
landing.on('exit', (code) => {
  docs.kill('SIGTERM');
  spawnSync('npx', ['astro', 'dev', 'stop'], { cwd: docsDir, stdio: 'ignore' });
  process.exitCode = code ?? 0;
});
