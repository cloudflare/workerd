# The AbortSignal suite's module set, defined once and shared by its cells so
# that both implementations run exactly the same code. embed paths resolve
# relative to this file.

@0xd5e8a3c1f7b29e64;

using Workerd = import "/workerd/workerd.capnp";

const modules :List(Workerd.Worker.Module) = [
  (name = "main", esModule = embed "main.js"),
  (name = "which-impl", esModule = embed "which-impl.js"),
  (name = "helpers", esModule = embed "helpers.js"),
  (name = "api-surface", esModule = embed "api-surface.js"),
  (name = "abort", esModule = embed "abort.js"),
  (name = "any", esModule = embed "any.js"),
  (name = "timeout", esModule = embed "timeout.js"),
  (name = "serialization", esModule = embed "serialization.js"),
  (name = "inspect", esModule = embed "inspect.js"),
  (name = "inheritance", esModule = embed "inheritance.js"),
  (name = "gc", esModule = embed "gc.js"),
  (name = "pollution", esModule = embed "pollution.js"),
];
