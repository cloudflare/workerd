# Single source of truth for the entrypoints suite's modules; every cell
# references them, so both implementations and every flag combination run
# exactly the same embedded code. embed paths resolve relative to THIS file.

@0xb7c3e9a2d4f61850;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "shape", esModule = embed "shape.js"),
  (name = "construct", esModule = embed "construct.js"),
  (name = "instance", esModule = embed "instance.js"),
  (name = "subclass", esModule = embed "subclass.js"),
  (name = "pollution", esModule = embed "pollution.js"),
  (name = "dispatch", esModule = embed "dispatch.js"),
];

# The service an instance is exported from (see instance-handler.js).
const instanceHandlerModules :List(Workerd.Worker.Module) = [
  (name = "instance-handler", esModule = embed "instance-handler.js"),
];
