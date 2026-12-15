# Dynamic Workers

A Dynamic Worker is code that a Worker loads at runtime through a Worker
Loader binding, such as code that a customer uploads or a model writes.
workerd compiles the code into a separate V8 isolate in the same process.
Cloudflare runs this feature in an [open
beta](https://developers.cloudflare.com/changelog/post/2026-03-24-dynamic-workers-open-beta/),
so the API can change. Read the [Cloudflare Dynamic Workers
documentation](https://developers.cloudflare.com/dynamic-workers/) and the
[API
reference](https://developers.cloudflare.com/dynamic-workers/api-reference/)
for the API.

workerd refuses `worker_loaders` in a `wrangler.json`, so the example uses
a `config.capnp`, the native workerd configuration format. The Worker
Loader binding is experimental and needs `--experimental`.

## Example

The [Dynamic Workers example](../../examples/dynamic-worker-tails) loads a
Worker from a string and sends its console logs to a Tail Worker.

<!-- workerd-example: dynamic-worker-tails -->

```sh
npx workerd serve --experimental ./dynamic-worker-tails/config.capnp
curl http://localhost:8787/
```

workerd prints the log line of the loaded Worker, then the copy that the
Tail Worker receives.

Dynamic Workers work in a cluster. To join one, a `config.capnp` also needs
a writable `disk` service named `do-storage`. Each instance compiles the
code that it loads, and a loaded Worker never moves to another instance. A
loaded Worker's modules can total 64 MiB, and its `env` 1 MiB.

## Memory limits

Each loaded isolate uses the same [default memory limit](workers.md#memory-limits)
as a regular Worker: `WORKERD_ISOLATE_MEMORY_MB` if set, otherwise V8's own limits.
Setting a limit on the host Worker changes only the host's limit.

To allow 64 MiB per loaded isolate, replace `workerLoader = ()` in the
example with `workerLoader = (limits = (memoryMb = 64))`. This overrides
the environment variable. Bindings that share an `id` must use the same limit.

If workerd terminates a loaded isolate for exceeding its limit, the host
Worker can load a fresh isolate under the same name.

## Differences from Cloudflare

- The loaded isolate runs in the workerd process, and workerd is not a
  hardened sandbox. Run untrusted code in a virtual machine.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
