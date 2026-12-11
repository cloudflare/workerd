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
npx workerd serve --experimental ./kv/wrangler.jsonc
curl -X PUT --data 'hello' http://localhost:8787/greeting
curl http://localhost:8787/greeting
curl -X DELETE http://localhost:8787/greeting
```

## Differences from Cloudflare

- The `id` of a `kv_namespaces` entry names the namespace and can be any
  string. The binding name is the default. workerd ignores
  `preview_id` and `remote`.
- A read returns the latest write, because one Durable Object holds the
  namespace. `cacheTtl` has no effect, but a value less than 30 fails.
  `cacheStatus` is `"MISS"`.
- KV does not work in a cluster yet. If a configuration with
  `kv_namespaces` joins a cluster with `--cluster-addr`, workerd does not
  start.
- A namespace has the write throughput of one Durable Object. Use more
  namespaces to increase it.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
