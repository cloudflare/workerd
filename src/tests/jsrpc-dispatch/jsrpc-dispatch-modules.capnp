# Single source of truth for the jsrpc-dispatch suite's modules; every cell
# references them, so every implementation and flag combination runs exactly
# the same embedded code. embed paths resolve relative to THIS file.

@0xd5a1c7e94b3f2860;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "fixtures", esModule = embed "fixtures.js"),
  (name = "class-members", esModule = embed "class-members.js"),
  (name = "plain-objects", esModule = embed "plain-objects.js"),
  (name = "functions", esModule = embed "functions.js"),
  (name = "nested-paths", esModule = embed "nested-paths.js"),
  (name = "names", esModule = embed "names.js"),
  (name = "invocation", esModule = embed "invocation.js"),
  (name = "proxies", esModule = embed "proxies.js"),
  (name = "legacy", esModule = embed "legacy.js"),
  (name = "errors", esModule = embed "errors.js"),
  (name = "pipelining", esModule = embed "pipelining.js"),
  (name = "pollution", esModule = embed "pollution.js"),
];
