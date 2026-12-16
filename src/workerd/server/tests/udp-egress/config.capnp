using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [
    (name = "main", worker = (
      modules = [(name = "index.mjs", esModule = embed "index.mjs")],
      # Internal UDP streams must work even when public constructors are explicitly disabled.
      compatibilityDate = "2000-01-01",
      compatibilityFlags = ["udp_egress", "streams_disable_constructors"],
      globalOutbound = "network",
      bindings = [(name = "OBJECT", durableObjectNamespace = (className = "Sender")),
                  (name = "NET", service = "network")],
      durableObjectNamespaces = [(className = "Sender", uniqueKey = "udp-sender")],
      durableObjectStorage = (inMemory = void),
    )),
    (name = "network", network = (allow = ["local"])),
  ],
  sockets = [(name = "http", address = "127.0.0.1:0", http = (), service = "main")],
);
