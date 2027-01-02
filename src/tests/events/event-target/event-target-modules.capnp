# The EventTarget suite's module sets, defined once and shared by its cells
# so that both implementations run exactly the same code. embed paths
# resolve relative to this file.

@0x81328ee76911563f;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "listeners", esModule = embed "listeners.js"),
  (name = "options", esModule = embed "options.js"),
  (name = "dispatch", esModule = embed "dispatch.js"),
  (name = "on-property", esModule = embed "on-property.js"),
  (name = "exceptions", esModule = embed "exceptions.js"),
  (name = "signal", esModule = embed "signal.js"),
  (name = "subclassing", esModule = embed "subclassing.js"),
  (name = "pollution", esModule = embed "pollution.js"),
  (name = "gc", esModule = embed "gc.js"),
  (name = "interop", esModule = embed "interop.js"),
];

# The legacy cells' modules: the behaviors the date-gated flags change, with
# the flags off.
const legacyModules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "legacy-main.js"),
  (name = "legacy-listener-conversion",
   esModule = embed "legacy-listener-conversion.js"),
  (name = "legacy-listener-this", esModule = embed "legacy-listener-this.js"),
  (name = "legacy-dispatch-attributes",
   esModule = embed "legacy-dispatch-attributes.js"),
  (name = "legacy-listener-exceptions",
   esModule = embed "legacy-listener-exceptions.js"),
  (name = "legacy-to-string-tag", esModule = embed "legacy-to-string-tag.js"),
];
