import { env } from 'cloudflare:workers';
// \0virtual:cloudflare/worker-entry
var worker_entry_default = {
  fetch() {
    return new Response(`Hello ${env.WORLD}!`);
  },
};
export { worker_entry_default as default };
