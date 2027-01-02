# The global scope suite's module set, defined once and shared by its
# cells so that both EventTarget implementations run exactly the same code.
# embed paths resolve relative to this file.

@0x83e1985df3486c0b;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "listeners", esModule = embed "listeners.js"),
  (name = "on-property", esModule = embed "on-property.js"),
  (name = "exceptions", esModule = embed "exceptions.js"),
  (name = "runtime-events", esModule = embed "runtime-events.js"),
  (name = "node-helpers", esModule = embed "node-helpers.js"),
];
