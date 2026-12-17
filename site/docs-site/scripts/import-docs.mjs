// Copies content/docs (GitHub-first Markdown) into src/content/docs as .mdx,
// the shape Nimbus reads. The output is generated and gitignored; edit the
// docs in content/docs.
// It does at import time what render-docs.js did at render time, so the HTML
// pages and the generated Markdown for agents (index.md, llms-full.txt) agree:
//   - README.md becomes index.md, and each page's leading "# Title" moves into
//     front matter, because DocsLayout renders the title as the h1;
//   - `<!-- workerd-example: NAME -->` expands to one titled fence per file in
//     content/examples/NAME;
//   - a relative .md link becomes a site route, and a link into examples/
//     becomes its text, since the example's files follow it on the page.
// Diagrams stay relative .svg images; src/lib/workerd-markdown.ts inlines them.
import { cpSync, mkdirSync, readdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { dirname, join, normalize, relative } from "node:path";
import { fileURLToPath } from "node:url";

const GITHUB = "https://github.com/cloudflare/workerd";
const LANG = {
  js: "js", mjs: "js", ts: "ts", json: "json", jsonc: "jsonc", py: "python",
  rs: "rust", html: "html", toml: "toml", sql: "sql",
};
// The sidebar order of the general pages; the Services group follows them.
const ORDER = ["configuration", "cluster", "kubernetes", "telemetry", "guarantees", "cloudflare-compat",
  "limitations", "security", "wasm", "agent-setup"];
const root = fileURLToPath(new URL("..", import.meta.url));
const repo = join(root, "content");
const from = join(repo, "docs");
const to = join(root, "src/content/docs");

function example(name) {
  const dir = join(repo, "examples", name);
  const files = readdirSync(dir, { recursive: true, withFileTypes: true })
    .filter((d) => d.isFile() && !d.name.startsWith("."))
    .map((d) => relative(dir, join(d.parentPath, d.name)))
    .filter((f) => !/(^|\/)README\.md$|\.lock$|package-lock\.json$/.test(f))
    .sort();
  if (!files.length) throw new Error(`docs reference missing example ${name}`);
  return files.map((f) => {
    const lang = f === "Dockerfile" ? "dockerfile" : LANG[f.split(".").at(-1)] ?? "text";
    const src = readFileSync(join(dir, f), "utf8").replace(/\n$/, "");
    const fence = src.includes("```") ? "````" : "```";
    return `${fence}${lang} title="${f}"\n${src}\n${fence}`;
  }).join("\n\n");
}

function link(rel, href) {
  if (/^(#|\/|[a-z][a-z0-9+.-]*:)/i.test(href)) return href;
  const [path, frag] = href.split("#", 2);
  const suffix = frag ? `#${frag}` : "";
  const target = normalize(join("docs", dirname(rel), path));
  if (target.startsWith("examples/")) return null;
  if (!path.endsWith(".md")) return href;
  if (!target.startsWith("docs/")) return `${GITHUB}/blob/main/${target}${suffix}`;
  const p = target.slice(5).replace(/\.md$/, "").replace(/(^|\/)README$/, "");
  return `/docs/${p ? `${p}/` : ""}${suffix}`;
}

rmSync(to, { recursive: true, force: true });
for (const rel of readdirSync(from, { recursive: true })) {
  if (rel.endsWith(".svg")) {
    mkdirSync(dirname(join(to, rel)), { recursive: true });
    cpSync(join(from, rel), join(to, rel));
    continue;
  }
  if (!rel.endsWith(".md")) continue;
  const md = readFileSync(join(from, rel), "utf8");
  const m = md.match(/^#\s+(.+)\n+/);
  if (!m) throw new Error(`${rel} needs a leading "# Title"`);
  const isIndex = rel === "README.md";
  const fm = [
    "---",
    `title: ${JSON.stringify(m[1].trim())}`,
    "sidebar:",
    ...(isIndex ? ["  label: Overview", "  order: 0"]
      : [`  order: ${rel.startsWith("services/") ? 100
        : ORDER.indexOf(rel.replace(/\.md$/, "")) + 1 || 50}`]),
    "---",
    "",
  ].join("\n");
  const body = md.slice(m[0].length)
    .replace(/^<!--\s*workerd-example:\s*([a-z0-9-]+)\s*-->$/gm, (_, name) => example(name))
    .replace(/(?<!!)\[([^\]]+)\]\(([^)\s]+)\)/g, (_, text, href) => {
      const url = link(rel, href);
      return url === null ? text : `[${text}](${url})`;
    });
  // .mdx, not .md: `nimbus-docs lint` (internal links, front matter) reads
  // only .mdx. The sources have no raw HTML or braces in prose, so they parse
  // as MDX unchanged once the example comments are expanded.
  const out = join(to, (isIndex ? "index.md" : rel) + "x");
  mkdirSync(dirname(out), { recursive: true });
  writeFileSync(out, fm + body);
}
console.log(`imported docs into ${relative(root, to)}`);
