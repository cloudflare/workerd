# The Event suite's module sets, defined once and shared by its cells so
# that both implementations run exactly the same code. embed paths resolve
# relative to this file.

@0xbdbedec493d287ed;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "construction", esModule = embed "construction.js"),
  (name = "cancelation", esModule = embed "cancelation.js"),
  (name = "propagation-flags", esModule = embed "propagation-flags.js"),
  (name = "custom-event", esModule = embed "custom-event.js"),
  (name = "subclassing", esModule = embed "subclassing.js"),
  (name = "pollution", esModule = embed "pollution.js"),
  (name = "interop", esModule = embed "interop.js"),
];

# The legacy cells' modules: the behaviors the date-gated flags change, with
# the flags off, and those modules of the main set that hold either way.
const legacyModules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "legacy-main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "legacy-instance-properties",
   esModule = embed "legacy-instance-properties.js"),
  (name = "legacy-to-string-tag", esModule = embed "legacy-to-string-tag.js"),
  (name = "pollution", esModule = embed "pollution.js"),
];
