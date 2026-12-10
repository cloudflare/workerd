import { DurableObject, env } from 'cloudflare:workers';
// src/index.ts
var Counter = class extends DurableObject {
  async increment() {
    const n = ((await this.ctx.storage.get('n')) ?? 0) + 1;
    await this.ctx.storage.put('n', n);
    return n;
  }
};
// \0virtual:cloudflare/worker-entry
var worker_entry_default = {
  async fetch(request) {
    if (new URL(request.url).pathname === '/kv') {
      await env.KV.put('k', 'v');
      return new Response(await env.KV.get('k'));
    }
    const { greet } = await import('./assets/greet-GbDnaK8U.js');
    const counter = env.COUNTER.get(env.COUNTER.idFromName('c'));
    return new Response(`${greet(env.WORLD)} ${await counter.increment()}`);
  },
};
export { Counter, worker_entry_default as default };
