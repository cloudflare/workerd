// Build-time syntax highlighting with @pierre/highlights (https://diffs.com/highlights), for Node only: the
// page gets [text, kind] runs, so the highlighter and its WebAssembly never ship to the browser.
// Kinds are the highlighter's token types; the page colours the ones it cares about (landing.css, .tok-*).
import { codeToTokens } from '@pierre/highlights';

// A CSS-variable theme whose colours are the token kind names, so each token reads back as var(--kind-<name>).
const KINDS = ['keyword', 'string', 'number', 'constant', 'property', 'function', 'type', 'variable', 'operator', 'punctuation', 'comment'];
const theme = { name: 'workerd-kinds', appearance: 'light', cssVariables: { prefix: '--kind-' }, style: { syntax: { ...Object.fromEntries(KINDS.map(k => [k, k])), boolean: 'constant' } } };

/** Lines of [text, kind] runs; kind is '' for plain text. Whitespace around a token is its own plain run,
 * so a highlight never spills into the gaps between tokens. */
export function highlightCode(code, lang) {
  return codeToTokens(code, { lang, theme }).tokens.map(line => line.flatMap(({ content, color }) => {
    const kind = color?.match(/^var\(--kind-([a-z]+)\)$/)?.[1] ?? '';
    const [, lead, text, trail] = content.match(/^(\s*)(.*?)(\s*)$/s);
    return [[lead, ''], [text, kind], [trail, '']].filter(([t]) => t);
  }).reduce((runs, [text, kind]) => (runs.at(-1)?.[1] === kind ? (runs.at(-1)[0] += text) : runs.push([text, kind]), runs), []));
}
