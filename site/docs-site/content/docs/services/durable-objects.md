# Durable Objects

A Durable Object is a single-threaded actor with its own SQLite database. On
one machine, workerd keeps the databases in `.cloudflare/state/workerd/v1/`, or
in the directory that `--data-dir` names. In a cluster, workerd copies each
database to the bucket, and any instance can serve an object. Read the
[Cloudflare Durable Objects documentation](https://developers.cloudflare.com/durable-objects/)
for the API.

## Example

The [counter example](../../examples/counter) uses `getByName()` to give
each path its own counter. `ctx.exports.Counter` gives the Worker access
to the class without a separate binding.

<!-- workerd-example: counter -->

```sh
workerd serve ./counter
curl localhost:8787/alice
```

## Class declarations

In `cloudflare.config.json`, `worker.exports` declares each Durable Object
class. See [TypeScript](../configuration.md#typescript) for the same
declaration in `cloudflare.config.ts`.

The `exports` map describes the current state of each class. For example,
these entries delete `Old` and rename `Room` to `Chat`.

```jsonc
"exports": {
  "Counter": { "type": "durable-object", "storage": "sqlite" },
  "Session": { "type": "durable-object", "storage": "legacy-kv" },
  "Old": { "type": "durable-object", "state": "deleted" },
  "Room": {
    "type": "durable-object",
    "state": "renamed",
    "renamedTo": "Chat"
  },
  "Chat": { "type": "durable-object", "storage": "sqlite" }
}
```

- A new entry creates the class. It must set `storage` to `sqlite` or
  `legacy-kv`.
- `"state": "deleted"` removes the class. Its objects stay on disk.
- `"state": "renamed"` with `renamedTo` moves the objects to the new
  class. The new class needs its own entry.

`ctx.exports.Counter` is available from compatibility date `2025-11-17`.
To expose the class as `env.COUNTER`, add this entry to `worker.env`.

```jsonc
"COUNTER": { "type": "durable-object", "worker": "counter", "exportName": "Counter" }
```

In Wrangler, `exports` goes at the top level and uses `renamed_to`. The
`migrations` array also works. Choose one way to declare the classes.

## In a cluster

Each object has one leader at a time, the instance that serves it, and the
other instances forward its calls there. The leader answers a write after
the bucket holds it. When the leader stops or its lease expires, another
instance restores the object from the bucket. See
[What workerd guarantees](../guarantees.md).

## Differences from Cloudflare

- workerd makes no placement, location, or jurisdiction promise.
  `newUniqueId({ jurisdiction })` and `namespace.jurisdiction()` throw.
- The key of each namespace contains the Worker `name`, so a Worker with a
  new name reaches new, empty objects. The old objects stay on disk.
- A Durable Object binding must name a class in the same Worker.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
