using Workerd = import "/workerd/workerd.capnp";

const config :Workerd.Config = (
  services = [(name = "main", worker = .worker)],
  sockets = [
    (name = "http", address = "localhost:8787", http = (), service = "main"),
  ],
);

const worker :Workerd.Worker = (
  modules = [(name = "entry.py", pythonModule = embed "src/entry.py")],
  compatibilityDate = "2026-01-01",
  compatibilityFlags = ["python_workers"],
);
