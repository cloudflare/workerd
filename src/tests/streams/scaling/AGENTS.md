# Queue scaling

Dequeue cost stays linear in every internal queue of both streams
implementations: buffered chunks, pending reads, pending pull-intos,
write requests, the writable controller's chunk queue, and the identity
stream's write snapshots. Each test drives one queue to 80k-160k
entries (identity: 80k, over a 16x range) and asserts, through
`helpers.js`, that the time grows by at most 4x the linear multiple of a
run at 1/8 (identity: 1/16) the size. The ratio is machine-independent,
and each size counts as its fastest run of up to five, so a burst of other
work on the machine does not fail it. The sizes sit well past the ~20k
entries at which V8 stops left-trimming a shifted array, where the
array-backed queues grew 40-500x.

Every chunk or byte is index-checked, so the buffers cannot lose or
reorder data as they grow and wrap.

## Cells

`scaling-cpp.wd-test`, `scaling-ts.wd-test` and `scaling-ts-compat.wd-test`
(TypeScript with `spec_compliant_streams` off) share
`scaling-modules.capnp`. They run with `size = "enormous"` and
`shard_count = 7` (one case per shard), are tagged `no-asan`, `no-tsan`, and
`no-ubsan`, and have no `@gc-stress` variant: a GC per continuation would
drown the timing. Sanitizers slow C++ far more than JIT-compiled JavaScript,
so under them a run's time stops tracking the queue. The assertion is a ratio
and holds on slow machines, but the runs are long: running all 7 cases
sequentially can exceed the 60 s CI test timeout under arm64 debug +
`@all-autogates` (the slowest case alone takes ~20 s there), and the C++ cell
takes 35-60 s per variant (an identity write costs ~375 µs there; locally 4 s
and 16 s), so Bazel runs each case in its own shard.

The C++ cell is `off-by-default`: it is the control, not the subject
(the suite guards the TypeScript queues), so it does not run in CI. Run
it with `bazel test //src/tests/streams/scaling:scaling-cpp@
--test_tag_filters=`. There is no legacy cell; nothing here depends on
a flag's unflagged side.

## Module map

| Module | Shapes |
| --- | --- |
| `readable.js` | pre-buffered backlog read back (20k → 160k); the same through both tee branches (10k → 80k); unawaited reads satisfied by enqueues (20k → 160k) |
| `readable-byte.js` | 64-byte BYOB fills over a backlog of one-byte chunks (16k → 128k); unawaited one-byte BYOB reads filled by one enqueue (10k → 80k) |
| `writable.js` | unawaited writes drained by a synchronous sink (20k → 160k) |
| `identity.js` | unawaited one-byte writes into an IdentityTransformStream, read back (5k → 80k) |

No divergences: both implementations are linear on every shape.
