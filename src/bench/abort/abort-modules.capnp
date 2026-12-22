# The AbortSignal benchmarks' module list, defined once so that every config
# embeds exactly the same code. embed paths resolve relative to this file.

@0xf9638edd8f630405;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "controller", esModule = embed "controller.js"),
  (name = "any", esModule = embed "any.js"),
  (name = "timeout", esModule = embed "timeout.js"),
  (name = "subrequest", esModule = embed "subrequest.js"),
  (name = "rpc", esModule = embed "rpc.js"),
];
