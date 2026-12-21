// /docs/agent-setup/prompt.md: the agent setup page as bare Markdown, the
// URL the landing's "Start Building Today" button tells an agent to fetch.
// Modelled on developers.cloudflare.com/agent-setup/prompt.md, it is the
// page content only: no front matter and no llms.txt preamble, which the
// page's own /docs/agent-setup/index.md keeps.
import type { APIRoute } from "astro";
import { getMarkdownPayload } from "@cloudflare/nimbus-docs/agent-endpoints";

export const prerender = true;

export const GET: APIRoute = async ({ request }) => {
  const payload = await getMarkdownPayload({
    collection: "manual",
    surface: "markdown",
    slug: "agent-setup",
    context: { request },
  });
  if (!payload) return new Response("Not found", { status: 404 });
  return new Response(`${payload.content.trimEnd()}\n`, {
    headers: { "Content-Type": "text/markdown; charset=utf-8" },
  });
};
