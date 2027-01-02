# The WebSocket suite's module set, defined once and shared by its
# cells so that both EventTarget implementations run exactly the same code.
# embed paths resolve relative to this file.

@0xc9159e4d761c9f72;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "listeners", esModule = embed "listeners.js"),
  (name = "handler-attributes", esModule = embed "handler-attributes.js"),
  (name = "on-property", esModule = embed "on-property.js"),
  (name = "close", esModule = embed "close.js"),
  (name = "node-helpers", esModule = embed "node-helpers.js"),
  (name = "gc", esModule = embed "gc.js"),
];
