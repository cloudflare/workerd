# Single source of truth for the KV suite: every cell references these
# constants, so each implementation runs exactly the same embedded code and
# the same services around it. embed paths resolve relative to THIS file.

@0xa32442c937aaee55;

using Workerd = import "/workerd/workerd.capnp";

# The suite proper, run by each cell's test worker, whose KV binding is the
# one under test.
const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "harness", esModule = embed "harness.js"),
  (name = "global-scope", esModule = embed "global-scope.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "receiver", esModule = embed "receiver.js"),
  (name = "wire", esModule = embed "wire.js"),
  (name = "serialization", esModule = embed "serialization.js"),
  (name = "arguments", esModule = embed "arguments.js"),
  (name = "errors", esModule = embed "errors.js"),
  (name = "get", esModule = embed "get.js"),
  (name = "bulk", esModule = embed "bulk.js"),
  (name = "list", esModule = embed "list.js"),
  (name = "put", esModule = embed "put.js"),
  (name = "delete", esModule = embed "delete.js"),
];

# The suite's flags. `experimental` exposes deleteBulk(), nodejs_compat
# provides node:assert and node:util, and streams_enable_constructors lets the
# tests build the ReadableStreams they put().
#
# Two date-gated flags change what KV does, and are pinned so that the
# `@` and `@all-compat-flags` variants agree:
#   capture_async_api_throws: put(), delete() and list() return a rejection
#     instead of throwing when an argument fails to convert. get() and
#     getWithMetadata() throw either way.
#   set_tostring_tag: the prototype has a Symbol.toStringTag of "KvNamespace".
# legacyFlags turns both off, for kv-cpp-legacy.wd-test.
const flags :List(Text) = [
  "experimental",
  "nodejs_compat",
  "streams_enable_constructors",
  "capture_async_api_throws",
  "set_tostring_tag",
];

const legacyFlags :List(Text) = [
  "experimental",
  "nodejs_compat",
  "streams_enable_constructors",
  "do_not_capture_async_api_throws",
  "do_not_set_tostring_tag",
];

# The KV service behind every binding in the suite. Its takeLog() awaits
# promises that its fetch() requests resolve, which needs
# handle_cross_request_promise_resolution under every compatibility date.
const mockWorker :Workerd.Worker = (
  modules = [(name = "mock", esModule = embed "mock.js")],
  compatibilityFlags = ["nodejs_compat", "handle_cross_request_promise_resolution"],
);

# The binding without the `experimental` flag.
const noExperimentalModules :List(Workerd.Worker.Module) = [
  (name = "no-experimental", esModule = embed "no-experimental.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
];

const noExperimentalWorker :Workerd.Worker = (
  modules = .noExperimentalModules,
  compatibilityFlags = ["nodejs_compat", "capture_async_api_throws", "set_tostring_tag"],
  bindings = [(name = "KV", kvNamespace = "kv-mock")],
);

const noExperimentalLegacyWorker :Workerd.Worker = (
  modules = .noExperimentalModules,
  compatibilityFlags = ["nodejs_compat", "do_not_capture_async_api_throws", "do_not_set_tostring_tag"],
  bindings = [
    (name = "KV", kvNamespace = "kv-mock"),
    (name = "LEGACY_FLAGS", json = "true"),
  ],
);

# The binding under spec_compliant_property_attributes, which changes method
# lengths. The flag is experimental.
const specAttributesWorker :Workerd.Worker = (
  modules = [(name = "spec-attributes", esModule = embed "spec-attributes.js")],
  compatibilityFlags = ["nodejs_compat", "experimental", "spec_compliant_property_attributes"],
  bindings = [(name = "KV", kvNamespace = "kv-mock")],
);

# Makes the KV calls whose spans spansTailWorker checks.
const spansWorker :Workerd.Worker = (
  modules = [
    (name = "spans", esModule = embed "spans.js"),
    (name = "harness", esModule = embed "harness.js"),
    (name = "which-impl", esModule = embed "which-impl.js"),
  ],
  compatibilityFlags = .flags,
  bindings = [
    (name = "KV", kvNamespace = "kv-mock"),
    (name = "MOCK", service = "kv-mock"),
  ],
  streamingTails = ["kv-spans-tail"],
);

const spansTailWorker :Workerd.Worker = (
  modules = [
    (name = "spans-tail", esModule = embed "spans-tail.js"),
    (name = "spans-recorder", esModule = embed "../common/spans-recorder.js"),
    (name = "harness", esModule = embed "harness.js"),
    (name = "which-impl", esModule = embed "which-impl.js"),
  ],
  compatibilityFlags = ["nodejs_compat"],
);
