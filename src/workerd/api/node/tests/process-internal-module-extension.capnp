using Workerd = import "/workerd/workerd.capnp";

const extension :Workerd.Extension = (
  modules = [
    ( name = "test:process-internal", esModule = embed "process-internal-module-extension.js" ),
  ]
);
