using Workerd = import "/workerd/workerd.capnp";

# The wrapper module behind the wrapped bindings of startup-snapshot-bindings-test. Only an
# internal module can produce a wrapped binding, and an extension is how a config supplies one.
const extension :Workerd.Extension = (
  modules = [
    ( name = "test:snapshot-wrapper",
      esModule = embed "startup-snapshot-bindings-wrapper.js",
      internal = true ),
  ]
);
