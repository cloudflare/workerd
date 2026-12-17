# Queues

[Queues](https://developers.cloudflare.com/queues/) is a message broker. A
producer sends a message, and a consumer receives it later in a batch.
workerd keeps the messages in SQLite-backed Durable Objects under
`.cloudflare/state/workerd/v1/queues/`. Read the
[Cloudflare Queues documentation](https://developers.cloudflare.com/queues/configuration/javascript-apis/)
for the API.

## Example

The [Queues example](../../examples/queues) sends a job for each request
and processes it in a queue handler. A job for a path that ends in `/fail`
retries twice, and then the example reads it from a dead-letter queue.

<!-- workerd-example: queues -->

Queues is experimental, so it needs `--experimental`:

```sh
workerd serve --experimental ./queues
curl http://localhost:8787/hello
curl http://localhost:8787/job/fail
```

workerd logs `processing job` for `/hello`. For `/job/fail`, it logs
`retrying job` three times and then `dead job`, in about 15 seconds.

## Differences from Cloudflare

- The same Worker produces and consumes messages. A Worker in another
  configuration cannot reach the queue.
- Declare the producer in `worker.env` and consumers in `worker.triggers`.
  workerd refuses `deliveryDelay` on a producer.
- workerd clamps `maxBatchSize` to 1 through 100, `maxBatchTimeout` to 60
  seconds, and `maxConcurrency` to 1024.
- workerd keeps a message for four days, and the period is fixed.
- workerd has no pull consumers, no Queues HTTP API, and no event
  notifications or subscriptions.

See also [Cloudflare compatibility](../cloudflare-compat.md#services).
