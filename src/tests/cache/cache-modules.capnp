@0xc7e1f0a2b5d34e91;

using Workerd = import "/workerd/workerd.capnp";

# Modules, flags and services shared by every cell of the cache suite, so that
# each cell runs exactly the same code against the same cache. Each
# cell's test worker is its own cacheApiOutbound: its fetch() (backend.js)
# records each request the Cache API sends and answers it.

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "backend", esModule = embed "backend.js"),
  (name = "harness", esModule = embed "harness.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "storage", esModule = embed "storage.js"),
  (name = "match", esModule = embed "match.js"),
  (name = "put", esModule = embed "put.js"),
  (name = "delete", esModule = embed "delete.js"),
];

# The suite's flags. nodejs_compat provides node:assert and node:util,
# streams_enable_constructors lets the tests build the ReadableStreams they
# put(), no_cf_botmanagement_default keeps workerd from adding a default
# botManagement to the cf blob the backend reads, and enable_request_signal
# lets the backend see a PUT that the Cache API gave up on (backend.js).
#
# Four date-gated flags change what the Cache API does. Three of them are
# pinned here, so that the `@` and `@all-compat-flags` variants agree, and
# the tests read them from Cloudflare.compatibilityFlags (harness.js):
#   capture_async_api_throws: an argument that fails to convert, and put()'s
#     refusal of an error response, reject rather than throw;
#   set_tostring_tag: the prototypes have a Symbol.toStringTag;
#   fetch_standard_url: a key is coerced to a Request whose URL is parsed as
#     the URL standard parses it, so a relative URL fails there, rather than
#     where the Cache API checks the key, and a space in the path is
#     percent-encoded.
# legacyFlags turns them off, for cache-cpp-legacy.wd-test. The fourth,
# cache_api_compat_flags, makes the Cache API pass the isolate's feature flags
# for FL along with each cache request. A wd-test can't observe it: workerd's
# CacheHttpClientImpl (server/factory/worker-factory.c++) drops
# featureFlagsForFl, so it is left to its default.
const flags :List(Text) = [
  "nodejs_compat",
  "streams_enable_constructors",
  "no_cf_botmanagement_default",
  "enable_request_signal",
  "capture_async_api_throws",
  "set_tostring_tag",
  "fetch_standard_url",
];

# The suite's flags, with the dateless opt-ins that change the classes'
# shapes: spec_compliant_property_attributes, under which the methods' lengths
# count their required arguments and the constructors are also own properties
# of the global, and immutable_api_prototypes, under which the constructors'
# `prototype` is read-only. The first is experimental, hence --experimental in
# BUILD.bazel.
const optInFlags :List(Text) = [
  "nodejs_compat",
  "streams_enable_constructors",
  "no_cf_botmanagement_default",
  "enable_request_signal",
  "capture_async_api_throws",
  "set_tostring_tag",
  "fetch_standard_url",
  "spec_compliant_property_attributes",
  "immutable_api_prototypes",
];

# The suite's flags, with the three date-gated flags above turned off.
const legacyFlags :List(Text) = [
  "nodejs_compat",
  "streams_enable_constructors",
  "no_cf_botmanagement_default",
  "enable_request_signal",
  "do_not_capture_async_api_throws",
  "do_not_set_tostring_tag",
  "fetch_legacy_url",
];

# Makes the cache calls whose spans spansTailWorker checks, against
# spansBackendWorker; spansTailWorker calls it once per case, the case named
# by the URL's path. Only cache-cpp.wd-test runs the three spans services: the
# spans depend neither on the streams nor on the flags that the other cells
# change.
const spansWorker :Workerd.Worker = (
  modules = [(name = "spans", esModule = embed "spans.js")],
  compatibilityFlags = ["nodejs_compat", "streams_enable_constructors"],
  cacheApiOutbound = "cache-spans-backend",
  streamingTails = ["cache-spans-tail"],
);

# Streams to the tail too, so that the tail sees each cache request continue
# the caller's trace under its cache span.
const spansBackendWorker :Workerd.Worker = (
  modules = [(name = "spans-backend", esModule = embed "spans-backend.js")],
  compatibilityFlags = ["nodejs_compat", "streams_enable_constructors"],
  streamingTails = ["cache-spans-tail"],
);

const spansTailWorker :Workerd.Worker = (
  modules = [
    (name = "spans-tail", esModule = embed "spans-tail.js"),
    (name = "spans-recorder", esModule = embed "../common/spans-recorder.js"),
  ],
  compatibilityFlags = ["nodejs_compat", "experimental"],
  bindings = [(name = "SPANS", service = "cache-spans")],
);
