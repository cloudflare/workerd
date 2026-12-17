import { readFileSync } from 'node:fs';
import { basename } from 'node:path';
import { fileURLToPath } from 'node:url';
import { highlightCode } from './highlight-code.js';

const ID = 'virtual:highlighted-code', RESOLVED = '\0' + ID;
const counter = new URL('../docs-site/content/examples/counter/', import.meta.url);
const samples = ['index.js', 'cloudflare.config.json'].map(name => fileURLToPath(new URL(name, counter)));

export default function highlightPlugin() {
  return {
    name: 'highlighted-code',
    resolveId: id => (id === ID ? RESOLVED : undefined),
    load(id) {
      if (id !== RESOLVED) return;
      const files = samples.map(file => {
        this.addWatchFile(file);
        const name = basename(file);
        const lang = name.split('.').pop();
        const lines = highlightCode(readFileSync(file, 'utf8').trimEnd(), lang);
        return { name, lang, lines };
      });
      return `export default ${JSON.stringify(files)};`;
    },
    handleHotUpdate({ file, server }) {
      if (!samples.includes(file)) return;
      const mod = server.moduleGraph.getModuleById(RESOLVED);
      if (mod) server.moduleGraph.invalidateModule(mod);
    },
  };
}
