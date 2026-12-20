# Single source of truth for the Durable Object namespace suite: every cell
# references these constants, so each implementation runs exactly the same
# embedded code and the same services around it. embed paths resolve
# relative to THIS file.

@0xc7d1e6a3b54f2918;

using Workerd = import "/workerd/workerd.capnp";

# The suite proper, run by each cell's test worker, whose NS binding is the
# one under test.
const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "harness", esModule = embed "harness.js"),
  (name = "objects", esModule = embed "objects.js"),
  (name = "global-scope", esModule = embed "global-scope.js"),
  (name = "namespace-surface", esModule = embed "namespace-surface.js"),
  (name = "arguments", esModule = embed "arguments.js"),
  (name = "id", esModule = embed "id.js"),
  (name = "loopback", esModule = embed "loopback.js"),
  (name = "serialization", esModule = embed "serialization.js"),
  (name = "hostile", esModule = embed "hostile.js"),
  (name = "polluted", esModule = embed "polluted.js"),
];

# The suite's flags. nodejs_compat provides node:assert and node:util, rpc
# lets the tests pass values to the Durable Objects, and enable_ctx_exports
# provides the loopback bindings.
#
# These change what the namespace or ID does, and are pinned so that the
# `@` and `@all-compat-flags` variants agree:
#   experimental, durable_object_get_existing: getExisting() exists;
#   enable_version_api: get() honours the `version` option;
#   allow_irrevocable_stub_storage: loopback stubs are persistent;
#   set_tostring_tag: the prototypes have a Symbol.toStringTag;
#   spec_compliant_property_attributes: methods have their real lengths;
#   capture_async_api_throws: storage.put() of a stub that can't be stored
#     rejects rather than throws (loopback.js persistentStubs);
#   unwrap_custom_thenables: a facet's StartupOptions are checked for a
#     `then` (loopback.js loopbackFacets recordedOptions).
# legacyFlags turns set_tostring_tag and spec_compliant_property_attributes
# off, for do-cpp-legacy.wd-test.
const flags :List(Text) = [
  "experimental",
  "nodejs_compat",
  "rpc",
  "enable_ctx_exports",
  "durable_object_get_existing",
  "enable_version_api",
  "allow_irrevocable_stub_storage",
  "capture_async_api_throws",
  "unwrap_custom_thenables",
  "set_tostring_tag",
  "spec_compliant_property_attributes",
];

const legacyFlags :List(Text) = [
  "experimental",
  "nodejs_compat",
  "rpc",
  "enable_ctx_exports",
  "durable_object_get_existing",
  "enable_version_api",
  "allow_irrevocable_stub_storage",
  "capture_async_api_throws",
  "unwrap_custom_thenables",
  "do_not_set_tostring_tag",
  "no_spec_compliant_property_attributes",
];

# Counter has storage, so `ctx.exports.Counter` is a loopback namespace and
# can start facets. Child has none, so `ctx.exports.Child` is a loopback
# class. Other backs a second namespace, for IDs of another namespace.
const durableObjectNamespaces :List(Workerd.Worker.DurableObjectNamespace) = [
  (className = "Counter", uniqueKey = "counter", enableSql = true),
  (className = "Other", uniqueKey = "other"),
];

# The namespace without the flags that add members or options, and without
# `ctx.exports`: disable_ctx_exports pins that off under every date. It binds
# the test worker's Counter, whose service name each cell passes in.
const noExperimentalModules :List(Workerd.Worker.Module) = [
  (name = "no-experimental", esModule = embed "no-experimental.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "harness", esModule = embed "harness.js"),
];

const noExperimentalFlags :List(Text) = [
  "nodejs_compat",
  "rpc",
  "disable_ctx_exports",
  "set_tostring_tag",
  "spec_compliant_property_attributes",
];

const noExperimentalLegacyFlags :List(Text) = [
  "nodejs_compat",
  "rpc",
  "disable_ctx_exports",
  "do_not_set_tostring_tag",
  "no_spec_compliant_property_attributes",
];
