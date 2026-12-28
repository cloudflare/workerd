# Run a cluster

To start a cluster step by step, see the
[overview](README.md#run-a-cluster). Clusters are experimental, so every
instance needs `--experimental`.

## Settings

Each instance reads the bucket and the cluster key from the environment,
and its cluster address from the command line:

```sh
export WORKERD_CLUSTER_BUCKET=s3://BUCKET/PREFIX
export WORKERD_CLUSTER_KEY=...
workerd serve --experimental --cluster-addr 10.0.0.1:7000
```

To see every variable and flag, run `workerd serve -h`. The help does
not give these details:

- The prefix in `s3://BUCKET/PREFIX`, `gs://BUCKET/PREFIX`, or
  `az://CONTAINER/PREFIX` lets clusters share a bucket.
- For R2, set `AWS_REGION=auto`. Without `AWS_REGION`, workerd uses
  `us-east-1`.
- For an `s3://` endpoint, workerd reads `AWS_ENDPOINT_URL_S3` before
  `AWS_ENDPOINT_URL`. With the default AWS endpoint, workerd uses
  virtual-hosted-style requests if the bucket name is one DNS label. The
  label must have 3 to 63 lowercase letters, digits, or hyphens. It must
  start and end with a letter or digit. These requests use
  `https://BUCKET.s3.REGION.amazonaws.com/KEY`. For all other bucket
  names, workerd uses path-style requests. It also uses path-style
  requests when you configure an endpoint. These requests use
  `ENDPOINT/BUCKET/KEY`.
- Some `s3://` stores accept only virtual-hosted-style requests. Volcengine
  TOS and Alibaba Cloud OSS are examples. For these stores, set
  `AWS_VIRTUAL_HOSTED_STYLE_REQUEST=true`. workerd adds `BUCKET.` before
  the endpoint host unless the host already starts with `BUCKET.`. If you
  set `AWS_VIRTUAL_HOSTED_STYLE_REQUEST=false`, workerd always uses
  path-style requests. This setting also applies to `workerd deploy`.
- `AWS_CREDENTIALS_FILE` names a file of `AWS_ACCESS_KEY_ID=`,
  `AWS_SECRET_ACCESS_KEY=`, and `AWS_SESSION_TOKEN=` lines. workerd reads
  the file again when it changes. Replace the file by rename, not in place.
- For `az://`, set `AZURE_STORAGE_ACCOUNT` to the name of the storage
  account. workerd signs its requests with the account key in
  `AZURE_STORAGE_KEY`. Without a key, it uses AKS Workload Identity. It
  does not use the managed identity of a VM.
- workerd reads the file that `WORKERD_CLUSTER_KEY_FILE` names, such as a
  mounted secret, at startup.
- Set `--cluster-advertise` when the others reach this instance at another
  address: with a wildcard such as `0.0.0.0:7000`, behind NAT, or in a
  container.
- In a `config.capnp`, the `cluster` block (`Config.cluster`) holds these
  settings. A `config.capnp` without a `cluster` block can join a cluster
  with `--cluster-addr`. Then it must have a writable `disk` service named
  `do-storage`. If the bucket has deployments with Durable Objects, each
  instance must also have this service.

Every instance must run the same configuration and code, because any
instance can forward any request to any other.

## The bucket

R2 and Amazon S3 pass the [storage test](guarantees.md#the-storage-test)
that each instance runs at startup. For `gs://`, workerd uses the
generation preconditions of Google Cloud Storage. For `az://`, workerd
uses the ETag conditions of Azure Blob Storage.

workerd keeps all of its data under `v1/` in the prefix, and on Azure the
records of multipart uploads under `uploads/`. Do not write there.

The bucket credentials control the cluster. See
[Protect the bucket](security.md#protect-the-bucket).

## The network

Put the cluster addresses on a private network, such as a VPC, WireGuard,
or Tailscale, and let the instances reach each other's cluster port.
Cluster traffic is not encrypted. For the addresses that workerd accepts,
see [Protect the cluster port](security.md#protect-the-cluster-port).

Run NTP on each machine. An instance exits when its clock and the bucket's
differ by more than 2 seconds. Two instances whose clocks differ by more
than 30 seconds cannot connect.

## Load balancing

The HTTP listener is on `localhost:8787` by default. To put a load balancer
in front, listen on the private address and terminate TLS at the load
balancer:

```sh
workerd serve --experimental --cluster-addr 10.0.0.1:7000 \
  -s http=10.0.0.1:8787
```

Send requests to any instance. The first instance that gets a request for an
object becomes its leader, and the others forward its requests there.
workerd does not move objects to balance load.

`GET /ready` on the cluster port answers 200 when the instance serves,
holds its lease, and has not received SIGTERM. Otherwise, it answers 503.
Use it as the health check and the readiness probe.

## Stop an instance

SIGINT (Ctrl-C) and SIGKILL stop an instance at once, as a crash does. To
give its objects to the others, stop it with SIGTERM. It then exits within
the stop timeout, 8 seconds by default. To change it, set
`WORKERD_CLUSTER_STOP_TIMEOUT_MS` in milliseconds, up to 3600000. This
variable overrides `stopTimeoutMs` in the `cluster` block of a
`config.capnp`:

1. `GET /ready` answers 503.
2. Each object completes its requests in flight, for up to half the
   timeout. Then the instance releases the object, and the next request on
   any instance claims it. A request for an object in a handoff waits, and
   then goes to the instance where the object runs next.
3. The instance accepts requests until at least 5 seconds after SIGTERM,
   because some load balancers are slow to see the change. If the timeout
   is less than about 6700 ms, it accepts requests for three quarters of
   the timeout instead. Then it lets its connections complete, and exits.

Set the supervisor's grace period above the timeout: `TimeoutStopSec` in
systemd, `docker stop -t` in Docker, or `terminationGracePeriodSeconds` in
Kubernetes.

Some load balancers send requests for a while after an instance fails its
health check. For these, set `WORKERD_SHUTDOWN_DELAY_MS`. The instance
serves for that long with `/ready` at 503, and then stops. A second
SIGTERM ends the delay. The grace period must cover the delay plus the
timeout.

A request to an object stays in flight until the caller reads the response
body, so an unread body makes the handoff wait for half the timeout. Read
or cancel each body that you do not use (`await res.body?.cancel()`).

## When an instance fails

When an instance crashes, its objects are unavailable until its
[lease](guarantees.md#the-lease) expires, about 20 seconds. Requests for
these objects fail during this time: each one waits some seconds, and
then workerd closes the connection without a response. Then the next
request for each object
claims it on another instance, which restores it from the bucket with every
acknowledged write. The other instances also fire the
[alarms](guarantees.md#alarms) of the failed instance.

An instance also exits when it [fences itself](guarantees.md#self-fencing),
for example when it cannot renew its lease in time. Run each instance under
a [supervisor](guarantees.md#the-supervisor) that restarts it.

## Roll out a new version

During a rollout, a request on one version can call an object on the
other, so the two versions must accept each other's calls.

1. Put the new project on every machine.
2. Send SIGTERM to one instance.
3. Start the new version on that machine.
4. Wait until `/ready` answers 200.
5. Do steps 2 to 4 for each of the other instances.

Each object runs the new version from its next activation.

When upgrading workerd itself, upgrade every instance before adding or
removing Durable Object or Workflow namespaces, so instances agree on
which nodes serve each namespace's alarms.

workerd keeps the record of each object's leader in `leader.json`. It does
not read the `own.json` records of earlier versions. If the bucket has
`own.json` records, start the cluster on a new prefix.

workerd keeps the cluster alarm index in `system/alarms/`. It does not read
the per-node `alarms/` records of earlier versions. If an existing cluster
bucket has idle alarms under `alarms/`, open those objects once after
upgrading so their alarms are re-indexed in `system/alarms/` (or start a
fresh empty cluster on a new prefix if existing data is not needed).

## Run under systemd

```ini
[Unit]
Description=workerd
After=network-online.target
Wants=network-online.target

[Service]
WorkingDirectory=/srv/counter
EnvironmentFile=/etc/workerd/cluster.env
ExecStart=/usr/local/bin/workerd serve --experimental \
  --cluster-addr 10.0.0.1:7000 -s http=10.0.0.1:8787
Restart=always
RestartSec=5
TimeoutStopSec=30

[Install]
WantedBy=multi-user.target
```

`/etc/workerd/cluster.env` holds the variables as `NAME=value` lines,
without `export`. Make it readable only by root.
Use the path from `command -v workerd` in `ExecStart`. For a source
config, make esbuild available to the service with `WORKERD_ESBUILD`.

## Run in Docker

The image `cloudflare/workerd` runs `workerd serve /app` with the HTTP
listener on port 8787. The image doesn't include esbuild.
[Build the counter](configuration.md#typescript) first and mount the
output read-only. Keep the state in a volume at `/data`.

```sh
docker run -d --name workerd --restart unless-stopped \
  --env-file /etc/workerd/cluster.env \
  -v workerd-data:/data -v /srv/counter/.cloudflare/output:/app/.cloudflare/output:ro \
  -p 10.0.0.1:8787:8787 -p 10.0.0.1:7000:7000 \
  cloudflare/workerd --experimental --data-dir=/data \
  --cluster-addr 0.0.0.0:7000 --cluster-advertise 10.0.0.1:7000
```

The container listens on every interface, so `--cluster-advertise` gives
the address where the others reach it. ufw does not block the ports that
Docker publishes, so publish them only on the private address, as here.
For read-only and non-root use, see the
[README of the image](https://github.com/cloudflare/workerd/blob/main/docker/README.md).

[Kubernetes](kubernetes.md) shows how to run a cluster behind a load
balancer on GKE (Google Cloud) with a GCS bucket, on EKS (Amazon AWS) with
an S3 bucket, or on AKS (Microsoft Azure) with an Azure Blob Storage
container.

## Services in a cluster

Durable Objects, D1, KV, Queues, R2, and Workflows keep their data in
the cluster bucket. See each [service page](README.md#services).

The objects of an earlier run without `--cluster-addr` stay on local disk,
and the cluster does not use them. A cluster keeps its objects under `do/`,
in the state directory and in the bucket.

`workerd deploy` publishes more Workers to the bucket, and every instance
serves them from its next start. See `workerd deploy -h`.
