# Facets

A facet is a child object inside a Durable Object, with a SQLite database of
its own. A root object starts a facet from a Durable Object class, so code
that the root runs gets durable storage without its own namespace.
Facets work in a cluster. Read the
[Cloudflare Durable Object Facets documentation](https://developers.cloudflare.com/dynamic-workers/usage/durable-object-facets/)
for the API.

## Example

The [facets example](../../examples/facets) starts one facet for each name
in the request path. Each facet counts its requests in its own database.
The facet class comes from `ctx.exports.App`, an exported class with
startup properties.

<!-- workerd-example: facets -->

```sh
npx workerd serve ./facets/wrangler.jsonc
curl http://localhost:8787/a
curl http://localhost:8787/b
```

## Facet classes

The `class` that the `ctx.facets.get()` callback returns can come from
`ctx.exports` or from a Worker Loader stub's `getDurableObjectClass()`.
`ctx.exports` supplies a class whether or not `exports` declares it. A
`durable_objects.bindings` namespace in `env` cannot supply one.

A facet runs on the leader of its root object. In a cluster, the
facet's database is part of the root object's log in the bucket, so it moves
with the root. The databases are separate, so a root transaction does not
include the writes of a facet.

## Differences from Cloudflare

- A [Worker Loader](dynamic-workers.md) class can supply a facet only from
  a `config.capnp` with `--experimental`.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
