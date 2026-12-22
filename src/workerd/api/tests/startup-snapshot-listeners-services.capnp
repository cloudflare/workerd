@0xf156f24b96de34cd;

# The case services of startup-snapshot-listeners-test.wd-test and
# startup-snapshot-listeners-ts-test.wd-test, one per case: each runs
# startup-snapshot-listeners-test.js with MODE set to the case's name. See
# startup-snapshot-listeners-test.js for what each case does and the runner asserts.

using Workerd = import "/workerd/workerd.capnp";

const compatibilityFlags :List(Text) = [
  "nodejs_compat",
  "typescript_implemented_streams",
  "experimental",
  "unsafe_module",
];

# Performance is an EventTarget only under this flag (or enable_nodejs_perf_hooks_module).
const performanceCompatibilityFlags :List(Text) = [
  "nodejs_compat",
  "typescript_implemented_streams",
  "experimental",
  "unsafe_module",
  "enable_global_performance_classes",
];

const control :Workerd.Service = (
  name = "control",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"control\"")],
  ),
);

const error :Workerd.Service = (
  name = "error",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"error\"")],
  ),
);

const rejections :Workerd.Service = (
  name = "rejections",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"rejections\"")],
  ),
);

const listeners :Workerd.Service = (
  name = "listeners",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"listeners\"")],
  ),
);

const signal :Workerd.Service = (
  name = "signal",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"signal\"")],
  ),
);

const passive :Workerd.Service = (
  name = "passive",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"passive\"")],
  ),
);

const capture :Workerd.Service = (
  name = "capture",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"capture\"")],
  ),
);

const replaced :Workerd.Service = (
  name = "replaced",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"replaced\"")],
  ),
);

const handleEvent :Workerd.Service = (
  name = "handleEvent",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"handleEvent\"")],
  ),
);

const abortListener :Workerd.Service = (
  name = "abortListener",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .compatibilityFlags,
    bindings = [(name = "MODE", json = "\"abortListener\"")],
  ),
);

const performanceListener :Workerd.Service = (
  name = "performanceListener",
  worker = (
    modules = [(name = "worker", esModule = embed "startup-snapshot-listeners-test.js")],
    compatibilityFlags = .performanceCompatibilityFlags,
    bindings = [(name = "MODE", json = "\"performanceListener\"")],
  ),
);
