import { DurableObject } from "cloudflare:workers";

// A facet. Each one counts requests in its own SQLite database.
export class App extends DurableObject {
  fetch() {
    const n = (this.ctx.storage.kv.get("n") ?? 0) + 1;
    this.ctx.storage.kv.put("n", n);
    return new Response(`${this.ctx.props.name}: ${n}\n`);
  }
}

// The root object starts one facet for each name in the path.
export class Supervisor extends DurableObject {
  fetch(request) {
    const name = new URL(request.url).pathname.slice(1) || "a";
    const facet = this.ctx.facets.get(name, () => ({
      class: this.ctx.exports.App({ props: { name } }),
    }));
    return facet.fetch(request);
  }
}

export default {
  fetch(request, env, ctx) {
    return ctx.exports.Supervisor.getByName("root").fetch(request);
  },
};
