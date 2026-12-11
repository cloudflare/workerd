# Durable Objects

A Durable Object is a single-threaded actor with its own SQLite database. On
one machine, workerd keeps the databases in `.cloudflare/state/workerd/v1/`, or
in the directory that `--data-dir` names. In a cluster, workerd copies each
database to the bucket, and any instance can serve an object. Read the
[Cloudflare Durable Objects documentation](https://developers.cloudflare.com/durable-objects/)
for the API.

## Example

The [counter example](../../examples/counter) keeps a counter in the
key-value storage of a Durable Object, and `idFromName()` gives each name
its own counter. The Worker reaches the class through `ctx.exports.Counter`,
so it needs no binding.

<!-- workerd-example: counter -->

```sh
npx workerd serve ./counter/wrangler.jsonc
curl 'http://localhost:8787/?name=alice'
```

## Class declarations

The `exports` map in `wrangler.jsonc` declares each Durable Object class.
The map gives the current state, with no tags and no history.

```jsonc
"exports": {
  "Counter": { "type": "durable-object", "storage": "sqlite" },
  "Session": { "type": "durable-object", "storage": "legacy-kv" },
  "Old": { "type": "durable-object", "state": "deleted" },
  "Room": {
    "type": "durable-object",
    "state": "renamed",
    "renamed_to": "Chat"
  },
  "Chat": { "type": "durable-object", "storage": "sqlite" }
}
```

- A new entry creates the class. It must set `storage` to `sqlite` or
  `legacy-kv`.
- `"state": "deleted"` removes the class. Its objects stay on disk.
- `"state": "renamed"` with `renamed_to` moves the objects to the new
  class. The new class needs its own entry.

The `migrations` array also works. One configuration cannot declare Durable
Objects in both `exports` and `migrations`.

`ctx.exports.Counter` is the namespace of a declared class. It is available
from compatibility date `2025-11-17`. A `durable_objects.bindings` entry,
with `name` and `class_name`, puts a namespace in `env` instead.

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
- `durable_objects.bindings` cannot name a class of another Worker. workerd
  refuses `script_name`.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
