# The value events suite's module sets, defined once and shared by its cells
# so that both implementations run exactly the same code. embed paths
# resolve relative to this file.

@0xd0b6b0b7e3c9a5f1;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "server", esModule = embed "server.js"),
  (name = "open-event", esModule = embed "open-event.js"),
  (name = "close-event", esModule = embed "close-event.js"),
  (name = "error-event", esModule = embed "error-event.js"),
  (name = "promise-rejection-event", esModule = embed "promise-rejection-event.js"),
  (name = "message-event", esModule = embed "message-event.js"),
];

# The legacy cells' modules: the class modules hold under every cell, since
# they branch on the date-gated flags they depend on.
const legacyModules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "legacy-main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "server", esModule = embed "server.js"),
  (name = "open-event", esModule = embed "open-event.js"),
  (name = "close-event", esModule = embed "close-event.js"),
  (name = "error-event", esModule = embed "error-event.js"),
  (name = "promise-rejection-event", esModule = embed "promise-rejection-event.js"),
  (name = "message-event", esModule = embed "message-event.js"),
];
