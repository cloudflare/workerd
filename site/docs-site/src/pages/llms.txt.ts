import { llmsRoute } from "@cloudflare/nimbus-docs/agent-endpoints";

// The agent setup prompt is the one URL an agent is told to fetch, so the
// site index names it.
export const { GET } = llmsRoute({
  body: (text) =>
    `${text.trimEnd()}\n\n## Agent setup\n\n- [Set up workerd](https://workerd.dev/docs/agent-setup/prompt.md): instructions for a coding agent to install workerd and run a first application\n`,
});
