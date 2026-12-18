// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "pyodide.h"

#include <workerd/io/worker.h>
#include <workerd/tests/test-fixture.h>

#include <capnp/serialize.h>
#include <kj/test.h>

#include <limits>

namespace workerd::api {
namespace {

KJ_TEST("getPythonSnapshotRelease") {
  capnp::MallocMessageBuilder arena;
  // TODO(beta): Factor out FeatureFlags from WorkerBundle.
  auto featureFlags = arena.initRoot<CompatibilityFlags>();

  {
    auto res = getPythonSnapshotRelease(featureFlags);
    KJ_ASSERT(res == kj::none);
  }

  featureFlags.setPythonWorkers(true);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "0.26.0a2");
    KJ_ASSERT(res.getFlagName() == "pythonWorkers");
    // The bundle integrity checksum is plumbed through from python_metadata.bzl.
  }

  featureFlags.setPythonWorkersDevPyodide(true);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "dev");
    KJ_ASSERT(res.getFlagName() == "pythonWorkersDevPyodide");
  }

  featureFlags.setPythonWorkers(false);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "dev");
    KJ_ASSERT(res.getFlagName() == "pythonWorkersDevPyodide");
  }

  featureFlags.setPythonWorkers20250116(true);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "dev");
    KJ_ASSERT(res.getFlagName() == "pythonWorkersDevPyodide");
  }

  featureFlags.setPythonWorkers20260610(true);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "dev");
    KJ_ASSERT(res.getFlagName() == "pythonWorkersDevPyodide");
  }

  featureFlags.setPythonWorkers314(true);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "dev");
    KJ_ASSERT(res.getFlagName() == "pythonWorkersDevPyodide");
  }

  featureFlags.setPythonWorkersDevPyodide(false);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "314.0.6");
    KJ_ASSERT(res.getFlagName() == "pythonWorkers314");
  }

  featureFlags.setPythonWorkers314(false);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "314.0.4");
    KJ_ASSERT(res.getFlagName() == "pythonWorkers20260610");
  }

  featureFlags.setPythonWorkers20260610(false);
  {
    auto res = KJ_ASSERT_NONNULL(getPythonSnapshotRelease(featureFlags));
    KJ_ASSERT(res.getPyodide() == "0.28.2");
    KJ_ASSERT(res.getFlagName() == "pythonWorkers20250116");
  }
}

kj::Array<const kj::byte> makeSerializedBundle(kj::StringPtr moduleName) {
  capnp::MallocMessageBuilder message;
  auto modules = message.initRoot<jsg::Bundle>().initModules(1);
  modules[0].setName(moduleName);
  modules[0].setType(jsg::ModuleRegistry::Type::INTERNAL);
  modules[0].setSrc("export default 1;"_kj.asBytes());
  auto serialized = capnp::messageToFlatArray(message);
  return kj::heapArray(serialized.asBytes());
}

KJ_TEST("PyodideBundleManager::setPyodideBundleDataIfAbsent keeps first bundle") {
  pyodide::PyodideBundleManager manager;
  KJ_EXPECT(manager.setPyodideBundleDataIfAbsent(kj::str("v1"), makeSerializedBundle("first.js")));
  auto holder = manager.getPyodideWasmModuleHolder("v1");
  const auto* firstHolder = &KJ_REQUIRE_NONNULL(holder);

  KJ_EXPECT(
      !manager.setPyodideBundleDataIfAbsent(kj::str("v1"), makeSerializedBundle("second.js")));

  auto bundle = manager.getPyodideBundle("v1");
  auto modules = KJ_REQUIRE_NONNULL(bundle).getModules();
  KJ_EXPECT(modules.size() == 1);
  KJ_EXPECT(modules[0].getName() == "first.js");
  auto holderAfter = manager.getPyodideWasmModuleHolder("v1");
  KJ_EXPECT(&KJ_REQUIRE_NONNULL(holderAfter) == firstHolder);
}

KJ_TEST("PythonConfig::bundleManager prefers shared manager when set") {
  pyodide::PyodideBundleManager shared;
  pyodide::PythonConfig ownConfig{
    .createSnapshot = false,
    .createBaselineSnapshot = false,
  };
  KJ_EXPECT(&ownConfig.bundleManager() == &ownConfig.pyodideBundleManager);

  pyodide::PythonConfig sharedConfig{
    .createSnapshot = false,
    .createBaselineSnapshot = false,
    .sharedPyodideBundleManager = shared,
  };
  KJ_EXPECT(&sharedConfig.bundleManager() == &shared);
}

KJ_TEST("PyodideMetadataReader::setCpuLimitNearlyExceededCallback validates signal offsets") {
  // Declared before `fixture` so it outlives the isolate-owned callback registered below.
  auto backing = kj::heapArray<kj::byte>({0x42, 0x11, 0x22, 0x00});
  TestFixture fixture;

  fixture.runInIoContext([&](const TestFixture::Environment& env) {
    auto state = kj::heap<pyodide::PyodideMetadataReader::State>(kj::str("main.py"),
        kj::Array<kj::String>(), kj::Array<kj::Array<kj::byte>>(), kj::str("dev"),
        pyodide::IsWorkerd::YES, pyodide::IsTracing::NO, pyodide::SnapshotToDisk::NO,
        pyodide::CreateBaselineSnapshot::NO, kj::none);
    auto reader = env.js.alloc<pyodide::PyodideMetadataReader>(kj::mv(state));

    auto makeView = [&]() {
      return kj::Array<kj::byte>(backing.begin(), backing.size(), kj::NullArrayDisposer::instance);
    };

    // Reject out-of-bounds sig_clock offsets without registering a callback.
    for (uint32_t badClock: {4u, 100u, std::numeric_limits<uint32_t>::max()}) {
      KJ_EXPECT_THROW_MESSAGE("jsg.RangeError: sig_clock offset out of bounds for wasm_memory",
          reader->setCpuLimitNearlyExceededCallback(env.js, makeView(), badClock, 0));
    }

    // Reject out-of-bounds sig_flag offsets without registering a callback.
    for (uint32_t badFlag: {4u, 100u, std::numeric_limits<uint32_t>::max()}) {
      KJ_EXPECT_THROW_MESSAGE("jsg.RangeError: sig_flag offset out of bounds for wasm_memory",
          reader->setCpuLimitNearlyExceededCallback(env.js, makeView(), 0, badFlag));
    }

    // Reject any index against an empty wasm_memory buffer.
    KJ_EXPECT_THROW_MESSAGE("jsg.RangeError: sig_clock offset out of bounds for wasm_memory",
        reader->setCpuLimitNearlyExceededCallback(env.js, kj::Array<kj::byte>(), 0, 0));

    KJ_EXPECT(Worker::Isolate::from(env.js).getCpuLimitNearlyExceededCallback() == kj::none);

    // Valid offsets succeed and update only the designated bytes when the callback runs.
    reader->setCpuLimitNearlyExceededCallback(env.js, makeView(), 0, 3);
    auto cb = Worker::Isolate::from(env.js).getCpuLimitNearlyExceededCallback();
    KJ_ASSERT_NONNULL(cb)();
    KJ_EXPECT(backing[0] == 0);
    KJ_EXPECT(backing[1] == 0x11);
    KJ_EXPECT(backing[2] == 0x22);
    KJ_EXPECT(backing[3] == 1);
  });
}

}  // namespace
}  // namespace workerd::api
