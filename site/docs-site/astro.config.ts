import { defineConfig } from "astro/config";
import tailwindcss from "@tailwindcss/vite";
import nimbus, {
  defineConfig as defineNimbusConfig,
} from "@cloudflare/nimbus-docs";
import { tableScroll } from "@cloudflare/nimbus-docs/markdown";
import { workerdDiagrams } from "./src/lib/workerd-markdown";
import { twoTone } from "./src/lib/shiki-two-tone";

const nimbusConfig = defineNimbusConfig({
  // CHANGE_ME: your site's canonical origin (no trailing slash). Drives
  // canonical URLs, absolute OG image URLs, robots.txt, sitemap, and the
  // links in /llms.txt — leaving the placeholder breaks all of them.
  site: "https://workerd.dev",
  // CHANGE_ME: your project's name — used for <title>, the home H1, and OG.
  title: "workerd",
  // CHANGE_ME: a one-line description of your docs — used for meta + OG.
  description: "Documentation for workerd, the open source Cloudflare Workers runtime.",
  locale: "en",
  // CHANGE_ME: your repository — shown as the GitHub link in the header.
  github: "https://github.com/cloudflare/workerd",
  socialImageAlt: "workerd documentation",
  // The collection's index is its group landing, so Overview is linked by hand.
  sidebar: {
    items: [{ label: "Overview", link: "/docs/" }, { autogenerate: { collection: "manual" } }],
  },
});

export default defineConfig({
  devToolbar: { enabled: false },
  // Keep /docs/getting-started working; the quick start is on the overview.
  redirects: { "/docs/getting-started": "/docs/#run-one-instance" },
  // Light and dark as CSS variables, which globals.css switches on data-mode.
  markdown: { shikiConfig: { themes: twoTone, defaultColor: false } },
  server: { port: 5242, host: "127.0.0.1" },
  // nimbus:adapter
  output: "static",
  // Tailwind v4 via its Vite plugin (the integration Astro recommends for
  // Tailwind v4 — replaces the PostCSS plugin, which doesn't build under
  // Astro 7's Vite 8 bundler).
  vite: {
    plugins: [tailwindcss()],
  },
  // Hover-prefetch link targets so full-page navigations feel instant without
  // a client-side router.
  prefetch: {
    prefetchAll: true,
    defaultStrategy: "hover",
  },
  integrations: [
    nimbus(nimbusConfig, {
      // Authoring rules are opt-in by design — your repo, your taste. The
      // two below are the load-bearing pair: frontmatter has to validate
      // against the content schema for the page to render properly, and
      // broken internal links are 404s for your readers. Add the others
      // (heading hierarchy, code-block language, style, etc.) when you're
      // ready to enforce them — see `nimbus-docs lint --help`.
      rules: {
        "nimbus/frontmatter-shape": "error",
        "nimbus/internal-link": "error",
      },
      markdown: {
        // Wrap wide tables so they scroll instead of overflowing the page
        // (styled by `.nb-table-scroll` in src/styles/prose.css).
        hastPlugins: [tableScroll()],
        // Inline the service diagrams so they follow the theme.
        mdastPlugins: [workerdDiagrams()],
        // `## Install {#install}` gives a heading a fixed id. A heading that
        // ends in other `{…}` text, such as `{account_id}` in a .md file, is
        // read as attributes too; remove this to keep it as text.
        features: { headingAttributes: true },
      },
    }),
  ],
});
