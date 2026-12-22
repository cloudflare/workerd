# The events benchmarks' module list, defined once so that both configs
# embed exactly the same code. embed paths resolve relative to this file.

@0x939db961c00e4823;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "construction", esModule = embed "construction.js"),
  (name = "dispatch", esModule = embed "dispatch.js"),
  (name = "runtime", esModule = embed "runtime.js"),
  (name = "websocket", esModule = embed "websocket.js"),
  (name = "service-worker-fetch", esModule = embed "service-worker-fetch.js"),
];
