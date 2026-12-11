# workerd

workerd is the open source JavaScript runtime of Cloudflare Workers. It
runs Workers and Durable Objects on your own machines, from the Wrangler
configuration of a Workers project.

One workerd instance keeps its Durable Objects on local disk. Several
instances that share an object store bucket form a cluster. Clusters are
experimental.

The source is at
[github.com/cloudflare/workerd](https://github.com/cloudflare/workerd),
under the Apache-2.0 license.

**workerd is not a hardened sandbox.** It isolates each Worker, but it does
not have the defense in depth that untrusted code needs. Run untrusted code
in a virtual machine. See [security](security.md).

## Run one instance

workerd bundles the Worker with esbuild, as Wrangler does. Make a project
with workerd and esbuild:

```sh
mkdir counter && cd counter
npm init -y
npm install -D workerd esbuild
```

Add these two files. The Worker gives each `name` its own Durable Object,
which counts its requests in SQLite.

<!-- workerd-example: counter -->

Start workerd. It reads the `wrangler.jsonc` in the directory:

```sh
npx workerd serve .
```

workerd will soon support `worker.config.json`, the file of the `cf`
command, in place of `wrangler.json`. See [Upcoming changes](limitations.md#upcoming-changes).

In another terminal, call the object twice:

```sh
curl 'http://localhost:8787/?name=alice'
curl 'http://localhost:8787/?name=alice'
```

The responses have `"n":1` and `"n":2`. Stop workerd with Ctrl-C, then
start it again. The count continues, because workerd keeps each object's
database in `.cloudflare/state/workerd/v1`.

`--watch` restarts workerd when a file changes. workerd refuses a Wrangler
key that it does not support. `npx workerd -h` lists the keys it accepts.

## Run a cluster

These steps start a cluster of three instances. Clusters are experimental,
so each instance needs `--experimental`.

You need:

- Three Linux machines on one private network. This page uses `10.0.0.1`,
  `10.0.0.2`, and `10.0.0.3`.
- An R2 bucket and an
  [R2 API token](https://developers.cloudflare.com/r2/api/tokens/) with
  Object Read & Write permission on it. Keep the token's access key ID and
  secret access key.

### Make a cluster key

Make the key one time. Every instance uses the same key:

```sh
openssl rand -hex 32
```

### Prepare each machine

On each machine, make the `counter` project as in
[Run one instance](#run-one-instance). Then set the bucket, its
credentials, and the key:

```sh
export AWS_ENDPOINT_URL=https://ACCOUNT_ID.r2.cloudflarestorage.com
export AWS_REGION=auto
export AWS_ACCESS_KEY_ID=...
export AWS_SECRET_ACCESS_KEY=...
export WORKERD_CLUSTER_BUCKET=s3://BUCKET/counter
export WORKERD_CLUSTER_KEY=...
```

The `counter` prefix keeps this cluster's keys apart from other data in the
bucket.

The instances connect to each other on port 7000. If a machine has a
firewall, allow this port from the private network, for example with ufw:

```sh
sudo ufw allow from 10.0.0.0/24 to any port 7000 proto tcp
```

### Start the instances

On each machine, start workerd with that machine's private address:

```sh
npx workerd serve --experimental . --cluster-addr 10.0.0.1:7000
```

Use `10.0.0.2:7000` and `10.0.0.3:7000` on the other two machines. Each
instance listens on its cluster address and writes it to its lease in the
bucket, where the others find it. There is no join step.

An instance answers `OK` on `/ready` when it serves:

```sh
curl http://10.0.0.1:7000/ready
```

### Call one object from every machine

Run this command on each machine in turn:

```sh
curl 'http://localhost:8787/?name=alice'
```

The count continues from machine to machine. The first instance that gets a
request for `alice` becomes its leader, and the others forward its requests
there. Each write waits for an upload to R2. In one test from virtual
machines in Los Angeles, a write took about half a second.

### Stop an instance

Use SIGTERM, not Ctrl-C, for this step. Ctrl-C stops workerd at once, as a
crash does, and its objects are unavailable until its lease expires, about
20 seconds later.

Stop the leader of `alice`, the first instance that you called:

```sh
pkill -x workerd
```

The instance gives its objects to the others and exits within 8 seconds.
Call `alice` on another machine. The count continues there.

## Durable Objects and instances

A Durable Object is a small server with a name and a private SQLite
database. You make one object for each user, document, chat room, or AI
agent. An object serves HTTP, holds WebSocket connections, sets alarms, and
makes outbound connections. It runs on one thread: a second request runs
only while the first waits at an `await`. The SQL API
(`ctx.storage.sql`) and the KV API (`ctx.storage.kv`) are synchronous.

Each workerd process is an **instance**, and the instances that share one
bucket are a **cluster**. An instance forwards a request for another
instance's object to that instance. To add capacity, start another instance
on the same bucket.

## Object lifecycle

An object is **active** while it handles an event and **idle** while it
waits. workerd removes an idle object from memory after 10 seconds. Its
instance stays its leader, and the next request activates it there again.
An object with no leader is only data in the bucket.

The constructor runs on each activation, because nothing stays in memory
between activations. A hibernated object also wakes this way, but its
WebSocket clients stay connected.

## Leaders and durability

Each object has one leader at a time, the instance that runs it, and its
alarms fire there. workerd acknowledges a write only after the bucket holds
it. When an instance stops, the others take over its objects and their
alarms. See [What workerd guarantees](guarantees.md).

## What do you build with Durable Objects

- **Real-time applications.** A multiplayer game, a chat room, or a
  collaborative document is one object, with no locks and no message bus.
- **Agents.** Each AI agent is one object, with its memory, schedule, and
  inbox in its own SQLite database. An inactive agent costs only its bytes
  in the bucket.
- **Sharded applications.** Each user, tenant, or device gets its own
  object and database, so the application is sharded from the start.

## Pages

- [Run a cluster](cluster.md)
- [Kubernetes](kubernetes.md)
- [Telemetry](telemetry.md)
- [What workerd guarantees](guarantees.md)
- [Cloudflare compatibility](cloudflare-compat.md)
- [Limitations](limitations.md)
- [Security](security.md)
- [WebAssembly](wasm.md)
- [Agent setup](agent-setup.md)

## Services

Each service page has an example and the differences from the Cloudflare
service.

- [Workers](services/workers.md)
- [Durable Objects](services/durable-objects.md)
- [Facets](services/durable-object-facets.md)
- [KV](services/kv.md)
- [Queues](services/queues.md)
- [D1](services/d1.md)
- [R2](services/r2.md)
- [Workflows](services/workflows.md)
- [Cron Triggers](services/cron-triggers.md)
- [Static assets](services/static-assets.md)
- [Dynamic Workers](services/dynamic-workers.md)
