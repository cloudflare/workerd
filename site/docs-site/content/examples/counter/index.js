import { DurableObject } from "cloudflare:workers";

export class Counter extends DurableObject {
  increment() {
    const { kv } = this.ctx.storage;
    const count = (kv.get("count") ?? 0) + 1;
    kv.put("count", count);
    return count;
  }
}

export default {
  async fetch(request, env, ctx) {
    const path = new URL(request.url).pathname;
    const counter = ctx.exports.Counter.getByName(path);
    return Response.json({ path, count: await counter.increment() });
  },
};
