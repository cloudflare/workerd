# Limitations

This page gives the changes that come soon and the limits of the current
release. For the supported services, APIs, and Wrangler configuration, see
[Cloudflare compatibility](cloudflare-compat.md).

## Upcoming changes

workerd is experimental. It will soon change in these ways:

- **The configuration file.** workerd reads `wrangler.json` and
  `wrangler.jsonc` now. It will soon support `worker.config.json`, the file
  that the `cf` command writes when it builds a Worker. Then one file
  works with workerd and with `cf`. The examples on this site will move to
  the new file.
- **KV and Queues in a cluster.** A configuration with `kv_namespaces` or
  `queues` will join a cluster. In a cluster, a KV read can be stale for
  up to its `cacheTtl`, 60 seconds by default.
- **Fields for a deploy to Cloudflare.** workerd will ignore `routes`,
  `observability`, `account_id`, `workers_dev`, and the other fields that
  apply only to a deploy to Cloudflare, and log a warning. Now these
  fields stop startup.

## General

- workerd is not a hardened sandbox. See [security](security.md).
- An instance runs JavaScript on one thread, so its Workers use one CPU
  core. Run more instances to use more cores.
- The `workerd` npm package has binaries for Linux x86-64, Linux ARM64,
  macOS, and Windows x86-64. The `cloudflare/workerd` Docker image is for
  Linux x86-64 and ARM64.

## Clusters

- Clusters are experimental, and every instance needs `--experimental`.
- A cluster runs one application. workerd has no account service,
  multi-tenant scheduler, or managed ingress.
- Each write waits for an upload to the bucket, so write latency is at least
  the bucket's latency. Instances do not copy writes to each other. See
  [The acknowledgement rule](guarantees.md#the-acknowledgement-rule).
- KV and Queues do not work in a cluster yet. A configuration with
  `kv_namespaces` or `queues` does not start with `--cluster-addr`. See
  [KV](services/kv.md#differences-from-cloudflare).
- The bucket must be an `s3://` store with conditional writes, such as
  Cloudflare R2 or Amazon S3, a `gs://` Google Cloud Storage bucket, or an
  `az://` Azure Blob Storage container. See
  [The bucket](cluster.md#the-bucket).
- On Azure Blob Storage, a write or delete of a key discards an R2
  multipart upload of that key that is in progress. See
  [R2](services/r2.md#differences-from-cloudflare).
- Every instance must run the same configuration. During a rollout, the two
  versions must accept each other's calls. See
  [Roll out a new version](cluster.md#roll-out-a-new-version).
- Only Durable Objects on local disk join the cluster. An object in memory
  stays on its instance.
- workerd does not import the Durable Objects of an earlier run without
  `--cluster-addr`. See
  [Services in a cluster](cluster.md#services-in-a-cluster).
- workerd does not move objects to balance load. An object stays on the
  instance that first activated it until that instance stops.
- A crashed instance's objects are unavailable until its lease expires.
  SIGINT (Ctrl-C) stops an instance as a crash does. See
  [When an instance fails](cluster.md#when-an-instance-fails).
- When an instance stops and gives an object to another instance, the
  object's WebSockets close. The clients must connect again.

## Network and security

- With a Wrangler configuration, the HTTP listener serves plain HTTP. See
  [Separate the listeners](security.md#separate-the-listeners).
- Cluster traffic is not encrypted, so the network must keep it
  confidential. See
  [Protect the cluster port](security.md#protect-the-cluster-port).
- To change the cluster key, you must stop every instance. See
  [Protect the cluster key](security.md#protect-the-cluster-key).
- The bucket credentials control the cluster. See
  [Protect the bucket](security.md#protect-the-bucket).
