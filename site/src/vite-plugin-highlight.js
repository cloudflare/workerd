// `import highlighted from 'virtual:highlighted-code'`: the code samples (src/code-samples.js) as highlighted
// runs, made at build and dev time (src/highlight-code.js). Edits to the samples reload the page.
import { fileURLToPath } from 'node:url';
import { highlightCode } from './highlight-code.js';

const ID = 'virtual:highlighted-code', RESOLVED = '\0' + ID;
const samples = fileURLToPath(new URL('./code-samples.js', import.meta.url));

export default function highlightPlugin() {
  return {
    name: 'highlighted-code',
    resolveId: id => (id === ID ? RESOLVED : undefined),
    async load(id) {
      if (id !== RESOLVED) return;
      this.addWatchFile(samples);
      const { WRANGLER_JSON, INDEX_JS } = await import(`${samples}?t=${Date.now()}`);
      return `export default ${JSON.stringify({ WRANGLER_JSON: highlightCode(WRANGLER_JSON, 'json'), INDEX_JS: highlightCode(INDEX_JS, 'js') })};`;
    },
    handleHotUpdate({ file, server }) {
      if (file !== samples) return;
      const mod = server.moduleGraph.getModuleById(RESOLVED);
      if (mod) server.moduleGraph.invalidateModule(mod);
    },
  };
}
