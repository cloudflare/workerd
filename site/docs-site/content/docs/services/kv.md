# KV

KV is a key-value store that a Worker reaches through a binding. workerd
keeps each namespace in one Durable Object, and each value over 64 KiB in
a separate file. Both are in `.cloudflare/state/workerd/v1/kv/`. Read the
[Cloudflare KV documentation](https://developers.cloudflare.com/kv/api/)
for the API.

## Example

The [KV example](../../examples/kv) reads, writes, and deletes values in a
KV namespace.

<!-- workerd-example: kv -->

KV is experimental, so it needs `--experimental`:

```sh
workerd serve --experimental ./kv
curl -X PUT --data 'hello' http://localhost:8787/greeting
curl http://localhost:8787/greeting
curl -X DELETE http://localhost:8787/greeting
```

## Differences from Cloudflare

- The `id` of a KV binding names the namespace. It defaults to the binding
  name.
- On one machine, a read returns the latest write. In a cluster, a read
  can be stale for up to its `cacheTtl`, 60 seconds by default.
- A namespace has the write throughput of one Durable Object. Use more
  namespaces to increase it.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
