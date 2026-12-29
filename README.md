# workerd

**Self-hosted distributed Durable Objects.**

`workerd` (pronounced "worker-dee") is the open-source JavaScript and
WebAssembly runtime behind [Cloudflare Workers](https://workers.dev). Use it to
self-host Workers and Durable Objects—standalone or as an experimental cluster
over an object store bucket—develop Workers locally (it powers Wrangler), or
run a programmable HTTP proxy.

## Quick start

Create two files in an `app/` directory:

`app/wrangler.json`

```json
{
  "main": "index.js",
  "no_bundle": true,
  "compatibility_date": "2026-10-01",
  "exports": {
    "Counter": {
      "type": "durable-object",
      "storage": "sqlite"
    }
  }
}
```

`app/index.js`

```js
import { DurableObject } from "cloudflare:workers";

export class Counter extends DurableObject {
  increment() {
    const n = (this.ctx.storage.kv.get("n") ?? 0) + 1;
    this.ctx.storage.kv.put("n", n);
    return n;
  }
}

export default {
  async fetch(request, env, ctx) {
    const name = new URL(request.url).pathname.slice(1) || "world";
    const counter = ctx.exports.Counter.getByName(name);
    const n = await counter.increment();
    return new Response(`Hello, ${name}! (visit ${n})\n`);
  },
};
```

Run it with npm or Docker:

```sh
npx workerd serve ./app/wrangler.json
# or:
docker run -p 8787:8787 -v ./app:/app cloudflare/workerd
```

Call the object twice:

```sh
curl http://localhost:8787/alice
curl http://localhost:8787/alice
# Hello, alice! (visit 1)
# Hello, alice! (visit 2)
```

`"no_bundle": true` skips esbuild; without it, `workerd` bundles `main` with
esbuild as Wrangler does. Bundling a `.wasm` imported with `import source`, as
worker-build's output does, needs esbuild 0.25 or later. State persists in
`.cloudflare/state/workerd/v1/` (or `--data-dir`); keep `.cloudflare/` out of
git. `serve` refuses a project that still has `.wrangler/state/workerd/`, where
workerd kept state before, and says how to move it. Pass `--watch` to reload on
edits, `-s http=*:8080` to change the listen address, or `npx workerd --help`
for all commands (`serve`, `test`, `bench`, `compile`, and experimental
[`repl`](docs/repl.md)). With `--inspector-addr`, a `.wasm` module's relative
source map URL is made absolute, resolved against the `.wasm` file's location,
so DevTools finds the map. Only a `sourceMappingURL` section after the code
section is rewritten, since code offsets must not move.

Run `workerd serve` in a project directory to use its `.cloudflare/output/`,
`cloudflare.config.json`, `wrangler.json`, or `wrangler.jsonc`, in that order.
Pass a file to override discovery.

To run the counter with esbuild, copy `app/index.js` to a new directory and
save this `cloudflare.config.json` beside it. Keep it out of `app/` so the
Docker command above still picks `wrangler.json`. The image has no esbuild.

```json
{
  "worker": {
    "name": "counter",
    "compatibilityDate": "2026-10-01",
    "entrypoint": "index.js",
    "exports": {
      "Counter": { "type": "durable-object", "storage": "sqlite" }
    }
  }
}
```

With esbuild on your PATH, run `workerd serve` in the new directory. workerd
bundles the entrypoint at startup. Only bundle trusted projects.

For `cloudflare.config.ts` or static assets, run `cf build` or `vite build`
first. To run a built Worker in Docker, copy only `.cloudflare/output/` into
the image's project directory. Restart workerd after each build. `--watch`
doesn't follow rebuilds.

## What is a Durable Object?

A small named server that owns one piece of state: a user, a document, or a
chat room.

- **Unique.** Exactly one exists per name, so every request for that name
  reaches the same object.
- **Durable.** Each object has its own SQLite database with synchronous reads
  and writes, stored on local disk or in the cluster's object store bucket.
- **Single-threaded.** Its code runs on one thread, making state easy to reason
  about.
- **Holds WebSockets.** Many clients connect to one object; it can hibernate
  with sockets open and wake on the next message.
- **Sleeps when idle.** Idle objects leave memory and wake on the next request,
  on any instance in the cluster.

Common uses: **AI agents** (one object per agent with its memory, schedule, and
inbox), **real-time apps** (games, chat rooms, collaborative docs without locks
or a message bus), and **sharded apps** (one object per user, tenant, or
device).

## Clustering (experimental)

Point several `workerd` processes at one object store bucket (`s3://`, such as
Cloudflare R2, `gs://` or `az://`) to form a cluster. Each Durable Object has
one leader at a time, any instance forwards requests to the leader, and when a
leader stops or loses its lease, another instance picks its objects up from the
bucket—no external consensus service.

Start each instance with the same 32-byte key (`openssl rand -hex 32`), bucket,
and that machine's private address:

```sh
export WORKERD_CLUSTER_KEY=...
export WORKERD_CLUSTER_BUCKET=s3://BUCKET/PREFIX
export AWS_ENDPOINT_URL=https://ACCOUNT_ID.r2.cloudflarestorage.com
export AWS_REGION=auto
export AWS_ACCESS_KEY_ID=...
export AWS_SECRET_ACCESS_KEY=...

npx workerd serve --experimental ./app --cluster-addr 10.0.0.1:7000
```

Each instance answers `200 OK` on `GET /ready` on its cluster port once ready.

- Clustering is experimental (`--experimental`). Every acknowledged write waits
  for its bucket upload.
- Stop with `SIGTERM` to drain and hand off objects (8 s default); `SIGINT`
  (Ctrl-C) exits immediately and objects wait for the ~20 s lease to expire.
- Peer traffic is authenticated with the cluster key but unencrypted. Run peers
  on a private network (VPC, WireGuard, Tailscale); public cluster addresses
  are refused by default.

See [samples/kubernetes/README.md](samples/kubernetes/README.md) for a
Kubernetes manifest and `workerd serve --help` for all cluster options.

## Supported services

| Service | What it is | Status |
| --- | --- | --- |
| Workers | Stateless request handlers | Supported |
| Durable Objects | Single-threaded actors with SQLite storage | Supported |
| Facets | Child objects inside a Durable Object | Supported |
| KV | Key-value store | Experimental |
| Queues | Message queue | Experimental |
| D1 | SQL database | Experimental |
| R2 | Object storage | Experimental |
| Workflows | Durable multi-step execution | Experimental |
| Cron Triggers | Scheduled handlers | Experimental |
| Static assets | Files served from a directory | Experimental |
| Cache API | The `caches` API, kept on disk | Experimental |
| Secrets Store | Read-only secrets from environment variables | Experimental |
| Rate limits | Request counters, kept in memory | Experimental |
| Dynamic Workers | Workers loaded at runtime | Experimental |
| Python Workers | Workers written in Python (`config.capnp`) | Experimental |

Experimental services require `--experimental` (except Dynamic Workers, which
need no flag, and Python Workers, which use the `python_workers` compatibility
flag). Unknown `wrangler.json` fields are errors. Run `workerd -h` and
`workerd serve -h` for the full list of supported `wrangler.json` fields,
environment variables, and binding caveats.

**Not supported:** Workers AI, AI Search, Vectorize, Hyperdrive, Browser
Rendering, Images, Stream, Media Transformations, Email Workers, Containers (in
`wrangler.json`), Pipelines, Workers for Platforms, VPC Services, and mTLS
certificates.

For full control (TLS sockets, multiple services, Python Workers), configure
`workerd` with Cap'n Proto instead of `wrangler.json`; see
[src/workerd/server/workerd.capnp](src/workerd/server/workerd.capnp) and
[samples/](samples) (start with [samples/wrangler](samples/wrangler) or
[samples/helloworld_esm](samples/helloworld_esm)).

`workerd` versions are dates matching the maximum supported
[compatibility date](https://developers.cloudflare.com/workers/platform/compatibility-dates/),
so upgrading never breaks Workers configured to an earlier date. See the
[launch blog post](https://blog.cloudflare.com/workerd-open-source-workers-runtime/)
for the runtime's design principles (web standards, capability bindings,
nanoservices).

## Security

**`workerd` is not a hardened sandbox.** It isolates Workers to their
configured bindings, but on its own lacks defense-in-depth against
implementation bugs. Run possibly-malicious code inside a virtual machine or
another secure sandbox. Cloudflare Workers
[adds multiple layers of defense-in-depth](https://blog.cloudflare.com/mitigating-spectre-and-other-security-threats-the-cloudflare-workers-security-model/).

In cluster mode, one cluster is one trust domain: bucket write access or the
cluster key grants full control over every Worker and object. Report
vulnerabilities via
[Cloudflare's bug bounty program](https://hackerone.com/cloudflare?type=team) or
[SECURITY.md](SECURITY.md).

## Running in production

- **Docker:** `docker.io/cloudflare/workerd` (distroless, non-root,
  `linux/amd64` and `linux/arm64`). See [docker/README.md](docker/README.md).
- **Kubernetes:** Multi-pod cluster manifest with graceful rollouts. See
  [samples/kubernetes/README.md](samples/kubernetes/README.md).
- **systemd:** Socket activation with `--socket-fd` under an unprivileged user.
  See [docs/systemd.md](docs/systemd.md).

Prebuilt npm binaries (`npx workerd ...`) are tested on Linux (`x86_64`,
`arm64`, glibc 2.35+), macOS (`x86_64`, `arm64`, macOS 13.5+ with
`xcode-select --install`), and Windows (`x86_64`), requiring `x86_64` SSE4.2 +
CLMUL or `arm64` CRC (`armv8.1-a`).

## Building and contributing

Build from source with [Bazelisk](https://github.com/bazelbuild/bazelisk) /
Bazel:

```sh
bazel build //src/workerd/server:workerd
```

See [docs/development.md](docs/development.md) for platform prerequisites
(Linux, macOS, Windows), release builds, local `wrangler dev` integration
(`MINIFLARE_WORKERD_PATH`), and IDE setup ([docs/vscode.md](docs/vscode.md)).
See [CONTRIBUTING.md](CONTRIBUTING.md) before opening a PR. Licensed under
[Apache-2.0](LICENSE).
