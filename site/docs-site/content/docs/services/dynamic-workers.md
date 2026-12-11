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

## Differences from Cloudflare

- The loaded isolate runs in the workerd process, and workerd is not a
  hardened sandbox. Run untrusted code in a virtual machine.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
