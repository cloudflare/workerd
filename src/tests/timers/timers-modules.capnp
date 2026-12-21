# Single source of truth for the timers suite's module set; every cell
# references it, so both implementations and every flag combination run
# exactly the same embedded code. embed paths resolve relative to THIS file.

@0xd5a2c8e14b7f3069;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "arguments", esModule = embed "arguments.js"),
  (name = "errors", esModule = embed "errors.js"),
  (name = "scheduling", esModule = embed "scheduling.js"),
  (name = "immediate", esModule = embed "immediate.js"),
  (name = "pollution", esModule = embed "pollution.js"),
];
