# Workers

A Worker is a request handler that uses the
[Cloudflare Workers API](https://developers.cloudflare.com/workers/runtime-apis/).
workerd runs each Worker in a V8 isolate, as Cloudflare does. In a cluster,
every instance runs the same Worker, so a load balancer can send a request
to any instance. Read the
[handlers documentation](https://developers.cloudflare.com/workers/runtime-apis/handlers/)
for the API.

## Example

The [hello example](../../examples/hello) returns a text response from a
`fetch` handler.

<!-- workerd-example: hello -->

```sh
npx workerd serve ./hello/wrangler.json
curl http://localhost:8787/
```

workerd listens on `localhost:8787`, as `wrangler dev` does. To listen on
another address, pass `-s http=ADDRESS`, for example `-s http=*:8080`.

The examples set `"no_bundle": true`, so they do not need esbuild. Without
it, workerd bundles `main` with esbuild, as Wrangler does. The `workerd`
npm package does not include esbuild. Install it with
`npm install -D esbuild`.

If you built your Worker with `cf build`, run `npx workerd serve .` in
the project directory. workerd reads `worker.config.json` from the build
output.

## Memory limits

By default, workerd uses V8's own limits. If V8 runs out of heap space,
the entire process can stop. To limit individual isolates instead, set
`WORKERD_ISOLATE_MEMORY_MB` when you start workerd. For example, to allow
128 MiB per isolate:

```sh
WORKERD_ISOLATE_MEMORY_MB=128 npx workerd serve ./hello/wrangler.json
```

All requests running in an isolate share its limit. If GC cannot free enough
memory, workerd terminates the isolate and starts a fresh one. Requests
in progress can fail. The Worker loses its JavaScript state. If a configured
Worker fails to restart, it rejects requests until you reload the configuration.

Use `durableObjectStorage.localDisk` to keep committed Durable Object data
across restarts. With `durableObjectStorage.inMemory`, recycling an
isolate can also discard that data.

In `config.capnp`, a `limits` block on a `Worker` or a
[dynamic Worker loader](dynamic-workers.md#memory-limits) overrides the
environment variable. For example, set `limits = (memoryMb = 512)` on a
Worker to allow 512 MiB for that Worker alone.

The maximum setting is 3584 MiB. Set `0` to use V8's own limits. An
isolate can temporarily exceed its limit, and the limit does not cap
the total memory used by the process. A single allocation too large for
V8 to retry can still stop the process.

## Differences from Cloudflare

- A `wrangler.json` project serves plain HTTP. To serve HTTPS, put a
  proxy in front of workerd, or use an `https` socket in a `config.capnp`.
  workerd does not manage a custom domain.
- workerd refuses a Wrangler field that it does not support, such as `ai`
  for Workers AI. It also refuses fields that apply only to a deploy to
  Cloudflare, such as `observability`, `routes`, `account_id`, and
  `workers_dev`. Remove these fields before you serve the project.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).

## Python Workers

workerd runs
[Python Workers](https://developers.cloudflare.com/workers/languages/python/)
on Pyodide, as Cloudflare does. A `wrangler.json` cannot name a `.py` file
as `main`, so the [Python example](../../examples/python) uses a
`config.capnp`, the native workerd configuration format. The Worker returns
the SHA-256 and the word count of the request body.

<!-- workerd-example: python -->

```sh
npx workerd serve ./python/config.capnp
curl --data 'hello from python' http://localhost:8787/
```

- A Python Worker needs the `python_workers` compatibility flag. The
  compatibility date selects the Pyodide and Python versions, as on
  Cloudflare.
- workerd downloads the Pyodide bundle, about 17 MB, when it starts. To
  keep a copy on disk, pass `--pyodide-bundle-disk-cache-dir DIR`.
- From compatibility date `2026-04-21`, the `workers` SDK is not built in.
  To use the built-in SDK with a later date, add the
  `disable_python_external_sdk` flag.
- workerd does not read `pyproject.toml` or scan `python_modules/`. A
  `config.capnp` names each module, so `pywrangler sync` adds no package.
  The example uses the standard library and the built-in `workers` SDK,
  because its compatibility date is before `2026-04-21`.
- A Python Worker works in a cluster. To join one, pass `--experimental`
  and `--cluster-addr`. The `config.capnp` must also have a writable `disk`
  service named `do-storage`.
