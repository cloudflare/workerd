# Single source of truth for the AsyncLocalStorage suite's module set; every
# cell references it, so both implementations and every flag combination run
# exactly the same embedded code. embed paths resolve relative to THIS file.

@0xb4e1f7a2c9d35860;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "arguments", esModule = embed "arguments.js"),
  (name = "semantics", esModule = embed "semantics.js"),
  (name = "propagation", esModule = embed "propagation.js"),
  (name = "requests", esModule = embed "requests.js"),
  (name = "gc", esModule = embed "gc.js"),
  (name = "termination", esModule = embed "termination.js"),
  (name = "depth", esModule = embed "depth.js"),
];
