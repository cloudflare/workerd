# What workerd guarantees

In a cluster, workerd makes two promises:

- One instance at a time serves a Durable Object, so two machines never
  write the same database.
- workerd acknowledges a write only after the bucket holds it, so it never
  loses an acknowledged write.

Both promises need a bucket whose conditional writes work, and a supervisor
that restarts instances.

## What the bucket must provide

- A conditional create: the write must fail when the key exists
  (`If-None-Match: *`).
- A conditional overwrite: the write must fail when the key changed after
  the read (`If-Match`).
- Read-after-write consistency: a read after a successful write must return
  that write.
- List-after-write consistency: a list request after a successful write must
  include the new key.

Cloudflare R2 and Amazon S3 provide all four. Google Cloud Storage ignores
`If-Match` on a PUT, so use a `gs://` URL for it, and workerd uses its
generation preconditions instead. Azure Blob Storage provides all four:
its ETag conditions give the conditional writes, and its strong
consistency gives the reads and lists after a write. Use an `az://` URL
for it.

## The storage test

Each instance runs the storage test at startup. `workerd deploy` runs the
same test before it uploads. The test creates a probe key. It lists keys
under the probe key. It tries to create the key again, overwrites the key,
and tries to overwrite it with a stale version. Finally, it deletes the
probe key. The test fails if the list request fails or does not include the
probe key. The second and fourth writes must fail, and the third write must
succeed. If a check fails, startup or deploy stops. No setting turns off
the test. The test finds conditional-header errors. It also finds
mismatches between path-style and virtual-hosted-style requests. Without
the test, these errors can occur later without a clear warning.

## The supervisor

Run each instance under a supervisor that restarts it with no limit, such
as systemd, Docker with a restart policy, or Kubernetes. An instance that
loses its lease fences itself and exits, and the cluster has less capacity
until it restarts. A restarted instance joins with a new identity, so it
does not wait for its old lease to expire.

## The mechanism

Each bucket key on this page is under `<prefix>/v1/`.

### The lease

Each instance keeps a lease in the bucket, `nodes/<instance>.json`, with
its address and an expiry 20 seconds after the write. It renews the lease
every few seconds, and lists the other leases every 3 seconds. An instance
counts another as live while that lease is valid by its own clock.

Each instance compares its clock with the bucket's. It exits when they
differ by more than 2 seconds, so a wrong clock cannot keep a dead lease
valid.

### The leader record

Each object has a leader record, `do/<namespace>/<object>/leader.json`,
that names its leader and a fencing epoch. An instance claims an object with
a conditional create when no record exists. It claims it with a
compare-and-swap when the leader released it or the leader's lease expired.
The bucket accepts only one of two claims to the same object. Each takeover
increases the epoch, so an epoch has only one writer.

### The epoch prefix

The leader writes each commit to `do/<namespace>/<object>/log/<epoch>/` as
Cap'n Proto frames of SQLite pages. It compacts the log into snapshots under
`snapshot/<epoch>/`. The epoch in the key is the fence. An instance that
is no longer the leader can continue to write, but only into an old prefix.

A takeover restores the last opened epoch and starts the next epoch from a
snapshot of it. A late write from the old leader goes where nothing reads
it. When the new epoch is open, no restore reads the older prefixes, and
the leader deletes them.

### The acknowledgement rule

A gate holds each output of an object until a durability proof covers every
write that the output can show:

- A write response.
- A read-only response, when the object has a committed write that no proof
  covers.
- An error response, because a thrown message can contain a value that the
  handler read.
- An outbound effect, such as a subrequest or a TCP write.
- Each chunk of a streamed body.

So a client cannot act on a value that a crash can still lose.

The proof is an upload of the commit into the object's current epoch
prefix. After the upload, workerd reads the leader record, and
acknowledges only if it still names this instance and this epoch. An
instance in a network partition can commit and upload into its old prefix,
but it does not acknowledge. The check reads the record, not a clock, so a
paused instance or a wrong clock cannot pass it.

Each acknowledgement waits for this proof, so each write takes at least one
upload to the bucket.

### Takeover

A takeover restores the object from the bucket alone, which has every
acknowledged write. It can lose a commit that the old leader did not
acknowledge, and no client saw the effect of that commit.

On SIGTERM, an instance uploads the commits that the bucket lacks, then
releases each object: it clears the leader in the leader record. The next
request on any instance claims the object with no wait for the lease.

### Self-fencing

An instance fences itself in these conditions:

- Its lease is about to expire, and it did not renew the lease.
- Its clock and the bucket's clock differ.
- Its lease record is different from the record that it wrote.
- Its event loop stalls for 60 seconds.

The instance exits at once, before the others can count its lease as
expired, and its open connections close. The fence writes nothing. The
others see the lease expire and claim its objects through their leader
records.

An instance that forwards a request does not send it again after the leader
fails, because the leader can have committed a write. The caller can retry
with a stable operation ID.

## Alarms

An object's alarm is in its SQLite database, so the alarm moves with the
object. A cluster-wide alarm index (`system/alarms/` in the bucket,
replicated through the same leader-and-log mechanism as a Durable Object)
only tells a serving instance to load the object, and the object's own
database decides if the handler runs.

When an event sets an alarm before its response boundary, workerd does not
send a successful response until the alarm index has durably recorded the
wake entry.

When an object's leader stops, the alarm index wakes a surviving instance
that serves the object's namespace when the alarm comes due. If the
instance leading the alarm index itself drains gracefully, it hands off
the index immediately. If it crashes, another instance takes over the
index once its lease expires (about 20 seconds). Until then, a commit
that sets a new or earlier alarm waits, on every instance, and fails
after 42 seconds if takeover has not completed.
