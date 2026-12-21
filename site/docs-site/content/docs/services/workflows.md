# Workflows

A Workflow is a durable function that runs as a named sequence of steps,
sleeps, and events. On one machine, workerd keeps each Workflow instance in
one Durable Object, under `.cloudflare/state/workerd/v1/workflows/`. In a
cluster, workerd copies the Workflow instances to the bucket, so another
instance can serve them. Read the
[Cloudflare Workflows documentation](https://developers.cloudflare.com/workflows/build/workers-api/)
for the API.

## Example

The [Workflow example](../../examples/workflow) fetches a document and
stores the result of a durable step.

<!-- workerd-example: workflow -->

Workflows are experimental, so they need `--experimental`:

```sh
npx workerd serve --experimental ./workflow/wrangler.jsonc
ID=$(curl -s http://localhost:8787/create)
curl "http://localhost:8787/status?id=$ID"
```

`/create` returns the new Workflow instance's id. The status is `running`
until the step has run, then `complete`, with the step's result as
`output`.

A Workflow instance's `run()` stays in memory until it finishes. It
runs again from its first line after a crash or a restart. It also runs
again after a sleep or an event wait of more than 60 seconds, when no other
part of it runs. A completed step then returns its stored result and does
not run its callback. A wait keeps its deadline. Put each side effect
inside a `step.do()` callback, as the
[rules of Workflows](https://developers.cloudflare.com/workflows/build/rules-of-workflows/)
require.

## Differences from Cloudflare

- A `workflows` entry takes `binding`, `name`, `class_name`,
  `limits.steps`, and `default_retention`. workerd ignores `concurrency`
  and `jurisdiction`. It refuses `schedules`, and a `script_name` that
  names another Worker.
- workerd keeps a finished Workflow instance for 30 days. `retention` or
  `default_retention` can set another period. `createBatch()` with an
  array ignores `retention`.
- workerd ignores `locationHint`. Only `createBatch()` with `instances`
  checks its value.
- workerd has no Workflows REST API. Use the binding instead.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
