# Single source of truth for the jsrpc-client suite's modules; every cell
# references them, so every implementation and flag combination runs exactly
# the same embedded code. embed paths resolve relative to THIS file.

@0xb7e2c94a1d6f3085;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "fixtures", esModule = embed "fixtures.js"),
  (name = "shapes", esModule = embed "shapes.js"),
  (name = "calls", esModule = embed "calls.js"),
  (name = "thenable", esModule = embed "thenable.js"),
  (name = "disposal", esModule = embed "disposal.js"),
  (name = "cancellation", esModule = embed "cancellation.js"),
  (name = "params", esModule = embed "params.js"),
  (name = "errors", esModule = embed "errors.js"),
  (name = "targets", esModule = embed "targets.js"),
];
