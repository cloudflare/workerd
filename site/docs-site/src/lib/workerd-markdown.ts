// Inlines a service diagram: a paragraph holding only a relative .svg image
// becomes the SVG itself in a figure, as render-docs.js did, so the diagram
// paints with the theme tokens (currentColor plus the .d-* classes in
// src/styles/workerd.css). The source stays a plain image, so GitHub renders
// the same file. Examples and links are handled at import time instead
// (scripts/import-docs.mjs), so the generated Markdown gets them too.
import { readFileSync } from "node:fs";
import { dirname, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import type { MdastPluginDefinition } from "satteri";

export function workerdDiagrams(): MdastPluginDefinition {
  return {
    name: "workerd:diagrams",
    paragraph(node, ctx) {
      const [img] = node.children;
      if (node.children.length !== 1 || img.type !== "image" || !ctx.fileURL) return;
      if (!img.url.endsWith(".svg") || /^(\/|[a-z][a-z0-9+.-]*:)/i.test(img.url)) return;
      const label = img.alt?.trim();
      if (!label) throw new Error(`${img.url} needs alternative text`);
      const svg = readFileSync(resolve(dirname(fileURLToPath(ctx.fileURL)), img.url), "utf8")
        .replace(/<\?xml[\s\S]*?\?>|<!DOCTYPE[\s\S]*?>/gi, "")
        // The file's own .d-* colours (for GitHub) never apply here (workerd.css wins), so drop them rather
        // than ship colours outside the palette.
        .replace(/\.d-[a-z]+\s*\{\s*color:\s*#[0-9a-f]{3,8};?\s*\}/gi, "")
        .replace(/@media\s*\(prefers-color-scheme:\s*dark\)\s*\{\s*\}/g, "")
        .replace(/\n\s*\n/g, "\n").trim();
      const aria = label.replaceAll("&", "&amp;").replaceAll('"', "&quot;");
      // An html node passes through verbatim in both .md and .mdx; a raw
      // string would be re-parsed as MDX, which mangles the SVG's <style>.
      return {
        type: "html",
        value: `<figure class="docs-diagram" role="img" tabindex="0" aria-label="${aria}">${svg}</figure>`,
      };
    },
  };
}
