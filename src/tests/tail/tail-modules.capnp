# The workers of the tail suite, other than the suite's own, defined once
# so that a cell for a second implementation can share them. embed paths
# resolve relative to this file. See AGENTS.md.

@0xb3a0f1c2d4e5f607;

using Workerd = import "/workerd/workerd.capnp";

# Its traces go to the suite (module syntax) and to the Service Workers
# syntax collector. Listed first in the cells, so that workerd test runs
# its `custom` test entrypoint, whose trace has custom event info, before
# the suite's tests look for that trace.
# - nodejs_compat: node:diagnostics_channel.
# - rpc: the Named entrypoint's methods, at the oldest date.
const producer :Workerd.Worker = (
  modules = [(name = "producer", esModule = embed "producer.js")],
  compatibilityFlags = ["nodejs_compat", "rpc"],
  durableObjectNamespaces = [
    (className = "Actor", uniqueKey = "tail-suite-actor"),
    (className = "Hibernator", uniqueKey = "tail-suite-hibernator"),
  ],
  durableObjectStorage = (inMemory = void),
  tails = ["suite", "sw-collector"],
);

# rpc: the Recorder's methods, at the oldest date.
const swCollector :Workerd.Worker = (
  serviceWorkerScript = embed "sw-collector.js",
  compatibilityFlags = ["rpc"],
  bindings = [
    (name = "RECORDER", durableObjectNamespace = (className = "Recorder", serviceName = "suite")),
  ],
);

# The chain Worker, relays.js's default entrypoint, whose one trace goes
# to each relay.
const chain :Workerd.Worker = (
  modules = [(name = "relays", esModule = embed "relays.js")],
  tails = [
    (name = "relays", entrypoint = "TailOnly"),
    (name = "relays", entrypoint = "TraceOnly"),
    (name = "relays", entrypoint = "TailAndTrace"),
    (name = "relays", entrypoint = "ClassTail"),
    (name = "relays", entrypoint = "LogsItem"),
    (name = "relays", entrypoint = "NoHandler"),
    (name = "relays", entrypoint = "NoHandlerToo"),
    (name = "relays", entrypoint = "Throws"),
    (name = "relays", entrypoint = "Rejects"),
    (name = "relays", entrypoint = "Awaits"),
    (name = "relays", entrypoint = "WaitUntilRejects"),
    "sw-relay-throws",
    "sw-relay-none",
  ],
);

# rpc: ClassTail and TailActor, at the oldest date.
const relays :Workerd.Worker = (
  modules = [(name = "relays", esModule = embed "relays.js")],
  compatibilityFlags = ["rpc"],
  bindings = [(name = "NAME", json = "\"relays\"")],
  durableObjectNamespaces = [(className = "TailActor", uniqueKey = "tail-suite-tail-actor")],
  durableObjectStorage = (inMemory = void),
  tails = ["suite"],
);

const swRelayThrows :Workerd.Worker = (
  serviceWorkerScript = embed "sw-relay-throws.js",
  tails = ["suite"],
);

const swRelayNone :Workerd.Worker = (
  serviceWorkerScript = embed "sw-relay-none.js",
  tails = [(name = "suite", entrypoint = "SwRelayNoneCollector")],
);

# The suite's modules, which are also the module syntax collector.
const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "harness", esModule = embed "harness.js"),
  (name = "describe", esModule = embed "describe.js"),
  (name = "expected", esModule = embed "expected.js"),
  (name = "item", esModule = embed "item.js"),
  (name = "fetch", esModule = embed "fetch.js"),
  (name = "event-infos", esModule = embed "event-infos.js"),
  (name = "logs", esModule = embed "logs.js"),
  (name = "module-syntax", esModule = embed "module-syntax.js"),
  (name = "service-worker-syntax", esModule = embed "service-worker-syntax.js"),
];
