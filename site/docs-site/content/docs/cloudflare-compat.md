# Cloudflare compatibility

workerd is the runtime of Cloudflare Workers, so each runtime API behaves
as it does on Cloudflare. This page lists only the differences. They come
from what Cloudflare's network adds around the runtime, and from the
cluster.

- **Yes**: implemented, except for the listed differences.
- **Partial**: a large part is not available.
- **Experimental**: can change without notice.
- **No**: not implemented.

workerd refuses an unsupported configuration at startup. If an unsupported
feature does not cause an error, that is a bug.

## Services

| service | status |
| --- | --- |
| [Workers](services/workers.md) | **Yes** |
| [Durable Objects](services/durable-objects.md) | **Yes** |
| [Facets](services/durable-object-facets.md) | **Yes** |
| [Static assets](services/static-assets.md) | **Experimental** |
| [Cron Triggers](services/cron-triggers.md) | **Experimental** |
| [Dynamic Workers](services/dynamic-workers.md) | **Experimental** |
| [KV](services/kv.md) | **Experimental** |
| [Queues](services/queues.md) | **Experimental** |
| [D1](services/d1.md) | **Experimental** |
| [Workflows](services/workflows.md) | **Experimental** |
| [R2](services/r2.md) | **Experimental** |
| [Python Workers](services/workers.md#python-workers) | **Experimental** |
| Secrets Store secrets | **Experimental** |
| Rate limiting | **Experimental** |
| Workers AI | **No** |
| AI Search | **No** |
| Vectorize | **No** |
| Hyperdrive | **No** |
| Browser Rendering | **No** |
| Images | **No** |
| Stream | **No** |
| Media Transformations | **No** |
| Email Workers | **No** |
| Containers | **No** |
| Pipelines | **No** |
| Workers for Platforms | **No** |
| VPC Services | **No** |
| mTLS certificates | **No** |

Experimental services need `--experimental`. Python Workers run without
it. Rate limits count in memory, on each instance. The value of a Secrets
Store secret comes from an upper-cased environment variable at startup
(for example `api-key` reads `API_KEY`), and `WORKERD_*` variable names
are reserved.

In a cluster, D1, R2, and Workflows keep their data in the bucket. KV and
Queues do not work in a cluster yet: if the configuration has
`kv_namespaces` or `queues`, workerd does not start with `--cluster-addr`.
`workerd deploy` takes only Workers, Durable Objects, and Facets.

## Runtime APIs

| API | status |
| --- | --- |
| [Fetch, Request, Response, and Headers](#fetch-request-response-and-headers) | **Yes** |
| [Bindings](#bindings) | **Yes** |
| Context | **Yes** |
| [Handlers](#handlers) | **Yes** |
| [RPC](#rpc) | **Yes** |
| Streams | **Yes** |
| Encoding | **Yes** |
| [WebSockets](#websockets) | **Yes** |
| Web Crypto | **Yes** |
| Web standards | **Yes** |
| WebAssembly | **Yes** |
| Performance and timers | **Yes** |
| Console | **Yes** |
| Node.js compatibility | **Yes** |
| [Cache](#cache) | **Partial** |
| HTMLRewriter | **Yes** |
| [TCP sockets](#tcp-sockets) | **Yes** |
| EventSource | **Yes** |
| MessageChannel | **Yes** |

### [Fetch, Request, Response, and Headers](https://developers.cloudflare.com/workers/runtime-apis/fetch/)

- An inbound `Request` has no Cloudflare edge fields in its `cf` object.
  workerd cannot know the geolocation, colo, or TLS metadata of a client.
- workerd retries a Durable Object call to another instance only when it
  can send the request body again, so it never retries a streamed body.
- With a Wrangler configuration, `fetch()` reaches only public addresses.
  See [TCP sockets](#tcp-sockets).

### [Bindings](https://developers.cloudflare.com/workers/runtime-apis/bindings/)

A Wrangler configuration gives `vars`, `secrets` (`secrets.required`), and
the bindings of the services in the [services table](#services). A build
output (`worker.config.json`) declares secrets as `{ "type": "secret" }`.
Declared secrets read the matching process environment variable at startup.
You can also supply values with `--env-file`. Nonempty environment variables
take precedence. If a secret is missing, `serve` exits or, with `--watch`,
waits for a config or env file edit. Restart workerd after changing the
shell environment. `test`, `bench`, and `repl` warn and omit missing
secrets from `env`.

When you compile a project, run the resulting binary with `--experimental`
for its cache service. It reads secrets at runtime and binds `null` for
missing values.

Only run project configurations you trust with workerd's environment.
Both declared secrets and Secrets Store bindings can expose credentials
such as `AWS_SECRET_ACCESS_KEY` to the Worker. Only `WORKERD_*` names are
reserved. Environment names are case-insensitive on Windows.

A `config.capnp` has more binding types, for example service bindings and
`hyperdrive`.

### [Handlers](https://developers.cloudflare.com/workers/runtime-apis/handlers/)

The `email` handler is not available.

### [RPC](https://developers.cloudflare.com/workers/runtime-apis/rpc/)

- A JS RPC call through a stub can fail once, as retryable, when the target
  instance stops. The stub's next call finds the object where it runs next.
  Retry with a stable operation ID.

### [WebSockets](https://developers.cloudflare.com/workers/runtime-apis/websockets/)

- A WebSocket cannot move to a new leader of a Durable Object. The client
  must reconnect.

### [Cache](https://developers.cloudflare.com/workers/runtime-apis/cache/)

workerd has no edge cache. With a Wrangler configuration and
`--experimental`, the Cache API keeps entries on disk, in
`.cloudflare/state/workerd/v1/cache/`. The instances of a cluster share one
cache. Each key has one home instance, chosen by rendezvous hashing, which
keeps the entry.

Without `--experimental`, every Cache API call throws
`No Cache was configured`. A `config.capnp` sets the cache service with
`cacheApiOutbound`.

### [TCP sockets](https://developers.cloudflare.com/workers/runtime-apis/tcp-sockets/)

- A Durable Object can keep a socket open across events while the object
  stays in memory.
- With a Wrangler configuration, workerd connects only to public
  addresses. A `fetch()` or `connect()` to a loopback or private address,
  such as `127.0.0.1` or `10.0.0.5`, fails. To reach a private address,
  use a `config.capnp`, and set the `internet` service to
  `network = (allow = ["public", "private"])`.
- workerd does not block the destination ports that Cloudflare blocks.

## Compatibility flags

workerd applies compatibility flags and compatibility dates as Cloudflare
does, because Cloudflare runs the same code. A flag that workerd marks as
experimental needs `--experimental`. A compatibility date in the future,
or after the newest date that the binary supports, stops startup.

## Wrangler configuration

workerd reads a `wrangler.jsonc` or `wrangler.json`. It does not read
`wrangler.toml`. To serve the build output from `cf build`, run
`npx workerd serve .` in the project directory. To use the Wrangler
configuration directly, pass its path.

```sh
npx workerd serve ./app/wrangler.jsonc
```

Run `npx workerd -h` to see the top-level keys that your version accepts,
and the keys that need `--experimental`. Any other top-level key stops
startup, for example `routes`, `services`, `containers`, `worker_loaders`,
`define`, `rules`, or `env`. `compatibility_date` is required.

workerd bundles `main` with esbuild, as Wrangler does. `no_bundle` skips
esbuild, and workerd loads `main` and the modules beside it as they are.
For the file types that it loads, see
[Prebuilt Workers](wasm.md#prebuilt-workers). A project with only static
assets can omit `main`.

workerd reads one Worker from a Wrangler configuration. Several Workers
that call each other through service bindings need a `config.capnp`.

A `config.capnp` is the full configuration format. It can configure every
workerd feature, including those without a Wrangler key.
