# The AbortSignal suite's module set, defined once and shared by its
# cells so that both EventTarget implementations run exactly the same code.
# embed paths resolve relative to this file.

@0xb26b0f5e688cc0de;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "listeners", esModule = embed "listeners.js"),
  (name = "onabort", esModule = embed "onabort.js"),
  (name = "dependent", esModule = embed "dependent.js"),
  (name = "node-helpers", esModule = embed "node-helpers.js"),
];
