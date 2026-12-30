# tail

What a buffered (legacy) tail Worker observes: the trace items it is given
(`TraceItem`, its event infos, `TraceLog`, `TraceException`,
`TraceDiagnosticChannelEvent`, in `api/trace.h`) and the event and
dispatch that deliver them (`TailEvent`/`TraceEvent` and
`ServiceWorkerGlobalScope::sendTraces()`, in `api/global-scope.c++`). The
suite runs on the C++ implementation, and pins what a tail Worker can see,
so that a second implementation of either part can run the same tests.

The suite follows the rules of `src/tests/streams/AGENTS.md` and
`src/tests/events/AGENTS.md`, except as Differences from the suite rules
says.

| Cell | Implementation |
| --- | --- |
| `tail-cpp` | the C++ classes in `api/trace.h` and `sendTraces()` |
| `tail-timestamps` | the same, without `--predictable` (timestamps only) |

## How it works

- `producer.js` (service `producer`) makes one trace per handler: fetch,
  JS RPC, scheduled, queue, connect, a Durable Object's fetch, alarm,
  hibernatable WebSocket message and close, and onHibernate, and a custom
  event from workerd test's test event. Its fetch routes log, throw,
  publish diagnostics channel events and go over the trace's size limit.
- The suite's Worker is also the producer's module syntax tail Worker
  (`harness.js`). For each item, `describeItem()` (`describe.js`) records
  its values, the shape of each object in it, identity across reads, what
  `JSON.stringify()`, `structuredClone()` and `util.inspect()` make of
  it, and what happens when the handler changes it.
- `sw-collector.js` is the producer's Service Workers syntax tail Worker.
  It records what its `'tail'` and `'trace'` listeners observe of the
  events, and the items as JSON.
- `relays.js` is the chain Worker (its default entrypoint) and its module
  syntax tail Workers, one named entrypoint per way a handler can be
  exported, including a `WorkerEntrypoint` class and a Durable Object
  (`TailActor`, the tail of a dynamic Worker). `sw-relay-throws.js` and
  `sw-relay-none.js` are Service Workers syntax ones. The suite tails the
  relays, so what a relay's handler logs and throws, and its outcome,
  reach the suite as an item with tail event info.
- The collectors leave their records in a Durable Object. Each trigger in
  `harness.js` lists the keys of the records it makes, and a test waits
  only for those, never for a fixed time. A record under a key no trigger
  lists ends the wait, so a key named differently fails at once with the
  keys there are. A test runs alone under a `workerd test` filter, except
  that `customEvent` and `syntaxesAgree` need the producer's `custom`
  entrypoint too, and say so when it didn't run.
- Each test compares a record with expected values written inline in the
  test modules. `assertItem()` (`expected.js`) compares a whole item, and
  derives from the expected values the shape of every object in it.

The tests branch on the flags that change what they observe, which
`which-impl.js` reads: `set_tostring_tag`,
`workers_api_getters_setters_on_prototype`, `enhanced_error_serialization`
and `enable_fast_jsg_struct`. Under the `@all-autogates` variant,
`TS_EVENT_TARGET` changes the event's own properties;
`usingTsEventTarget` reads which `Event` runs. Stacks are compared by what
comes before their frames, so module names and line numbers don't matter.

## What it pins

| Module | Tests |
| --- | --- |
| `item.js` | `itemJson`, `itemClone`, `itemInspect`, `itemIdentity`, `itemMutation` |
| `fetch.js` | `fetchEvent`, `fetchToNamedEntrypoint`, `actorFetchEvent` |
| `event-infos.js` | `jsRpcEvent`, `scheduledEvent`, `queueEvent`, `alarmEvent`, `hibernatableWebSocketEvents`, `onHibernateEvent`, `connectEvent`, `customEvent`, `tailEvent` |
| `logs.js` | `logs`, `exceptions`, `diagnosticsChannelEvents`, `truncated` |
| `module-syntax.js` | `moduleHandler`, `durableObjectTail` |
| `service-worker-syntax.js` | `serviceWorkerEvents`, `syntaxesAgree`, `serviceWorkerListeners` |

- Item values and shape, asserted whole by `assertItem()` in the tests
  of fetches, event infos and logs: workerd leaves `scriptName` null and
  `scriptVersion`, `dispatchNamespace`, `scriptTags`, `preview` and
  `tailAttributes` undefined, and reports no CPU or wall time;
  `entrypoint` and `durableObjectId` are set where they apply;
  `--predictable` makes timestamps 0, and without it they are
  milliseconds since the epoch (`tail-timestamps`). The runtime objects'
  properties are own, read-only, enumerable and configurable data
  properties, in the reverse of their declaration order; the lists are
  plain, unfrozen arrays.
- The item as an object: `Object.keys()` and JSON, which leaves out
  undefined properties (`itemJson`); `structuredClone()` throws for the
  item and every object in it (`itemClone`); `util.inspect()` output
  (`itemInspect`); reads return the same object, `getUnredacted()` a new
  request each time, which shares `cf` with the redacted one
  (`itemIdentity`); assigning throws, redefining, deleting and adding work
  (`itemMutation`).
- Fetch: method, cf, headers, response status, header and URL redaction
  and `getUnredacted()` (`fetchEvent`); no response when the handler
  throws (`exceptions`).
- Each other event info: `jsRpcEvent`, `scheduledEvent`, `queueEvent`,
  `alarmEvent` (`scheduledTime` is a Date of the time the alarm was set
  for), `hibernatableWebSocketEvents` (including the identity and mutation
  of the nested `Message`), `onHibernateEvent`, `connectEvent`,
  `customEvent`, `tailEvent`.
- Logs at every level, arguments JSON can't encode, `errorInfo` with and
  without a stack (`logs`); exceptions from Errors, a renamed Error,
  thrown non-Errors and `waitUntil()` rejections (`exceptions`);
  diagnostics channel messages, including uncloneable and undefined ones
  (`diagnosticsChannelEvents`); the size limit for each, and `truncated`
  (`truncated`); the outcomes `ok` and `exception` (`fetchEvent`,
  `exceptions`, `scheduledEvent`).
- Module syntax: `tail(events, env, ctx)` is given a plain array and the
  Worker's env; a `WorkerEntrypoint`'s and a Durable Object's `tail()` get
  three arguments and their env on `this`; `tail()` is preferred over
  `trace()`; the error without either; a handler that throws, rejects,
  awaits, or rejects in `ctx.waitUntil()`; what `console.log(item)`
  records (`moduleHandler`, `durableObjectTail`).
- Service Workers syntax: `TailEvent === TraceEvent`, `new TailEvent()`
  throws, the prototype chain and own properties, `'tail'` then `'trace'`
  with separate items of the same values, `events !== traces` over the
  same items (`serviceWorkerEvents`); both syntaxes see the same values
  for every item the producer makes (`syntaxesAgree`); a throwing
  `'tail'` listener stops the `'trace'` event, and a Worker without
  listeners isn't failed (`serviceWorkerListeners`).

## Quirks

Pinned as they are.

In the code being ported, which a port keeps or lists in the ledger:

- `HibernatableWebSocketEventInfo`'s one property is `getWebSocketEvent`.
- Header redaction matches substrings, so `x-keyboard` is redacted.
- Own properties are in the reverse of their declaration order.
- `getUnredacted()` is an enumerable property of the request's prototype.
- When a `'tail'` listener throws, the `'trace'` event isn't dispatched, at
  either date.
- The missing-handler warning is logged for the first failed delivery in
  an isolate only.
- A module `tail()` that rejects has outcome `ok` and an exception, where
  one that throws has outcome `exception`.
- `console.log(item)` records the item's string tag.

Input the suite relies on, decided before the trace reaches the tail
Worker (the tracer, JSG, the console):

- Without `enhanced_error_serialization`, an exception from an Error whose
  `name` the handler set has the class's name and keeps the stack's first
  line.
- A fetch's response status is recorded only once the caller has read the
  body (the triggers read every body), and a WebSocket upgrade's 101 isn't
  recorded.
- The limits: 256 KiB per trace, an exception's message cut to 4 KiB with
  its stack dropped, and the entry that says so.
- How `console.log()` encodes what JSON can't (functions, symbols,
  bigints, cycles).

## Not covered here

- Only the Cloudflare runtime sets `scriptName`, `scriptVersion`,
  `dispatchNamespace`, `scriptTags`, `preview` and `tailAttributes`, and a
  non-null `TailItem.scriptName`, and runs `UnsafeTraceMetrics`, so its
  own tests cover them.
- Email events, a hibernatable WebSocket error event, and the `workflow`
  execution model: workerd has no way to make them. (A message larger
  than the Actor's limit is delivered in-process, and a dropped
  connection makes a close event.)
- A trace without event info, which `sendTracesToExportedHandler()` drops,
  and a delivery of more than one trace (and their order): workerd makes
  neither.
- Outcomes other than `ok` and `exception`.

## Tests that live elsewhere

- `src/workerd/api/tests/errorinfo-tail-test.js`: `errorInfo` of logged
  errors, across more error types.
- `src/workerd/api/tests/tail-cf-gc-test.js`: a GC regression for the
  fetch request's `cf`.
- `src/workerd/api/tests/tail-worker-test-dummy.js` and
  `tail-worker-test-event-log.js`: buffered tail Workers in
  `tail-worker-test.wd-test`, which mostly pins streaming tails.
- `src/workerd/api/tests/diagnostics-channel-tail*.js`: diagnostics
  channel events, through a streaming tail.

## Differences from the suite rules

- **Both dates rather than pinned flags.** The flags the suite depends on
  change what the producer, the suite's Worker, the relays and
  `sw-collector.js` do, and `tail-modules.capnp` defines each of those
  Workers once for every cell. Pinning the flags would take a second
  definition of each for a legacy cell. Instead, the configs set neither
  a date nor these flags, the wd_test variants run the suite at the
  oldest and newest dates, and the tests branch on each flag and assert
  both sides exactly.
- **Helper modules.** Besides the behaviour modules and `which-impl.js`,
  the suite's Worker runs `harness.js` (the collectors and the triggers),
  `describe.js` (what is recorded of an item) and `expected.js` (the
  expected values the behaviour modules share).
- **`tail-timestamps`** is a second C++ cell, with modules of its own,
  since `--predictable` is a `wd_test` argument rather than a config
  setting.

## Timing

Every variant of a cell has to finish well within the 15s medium-test
timeout. Much of a cell's time is starting its Workers: on an x64 debug
executor, the tests themselves take about 1.6s of `tail-cpp`'s 2-4s.
The slowest CI run, `tail-cpp@all-autogates` on ARM64 debug, took 5.1s,
and 10.2s of 60s under TSan. These are the test process's wall time,
the `execute` span in the Bazel profile; the `Testing` action around it
also fetches the inputs, which takes another 4-8s that the timeout
doesn't cover. Sharding a cell wouldn't help much, since each shard
starts every Worker. If a cell nears 7s, cut the Workers it starts.

## Adding a second implementation

A port adds a cell, `tail-ts.wd-test`, sharing `tail-modules.capnp`, whose
config enables the port's autogate and sets the suite's Worker's
`USING_TS_IMPL` binding to `true`; `tail-cpp`'s
`all_autogates_variant_excludes` then names the autogate. Each intended
difference is asserted on both sides, branching on `usingTsImpl` from
`which-impl.js`, and listed in the ledger.

## Ledger

Intended differences of a second implementation. None yet.

| # | Area | C++ | Port | Test |
| --- | --- | --- | --- | --- |
