// Copyright (c) 2017-2022 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0
#include "pyodide.h"

#include <workerd/io/compatibility-date.h>
#include <workerd/io/features.h>
#include <workerd/io/io-context.h>
#include <workerd/util/strings.h>

#include <pyodide/generated/pyodide_extra.capnp.h>

#include <capnp/dynamic.h>
#include <capnp/schema.h>
#include <kj/array.h>
#include <kj/common.h>
#include <kj/compat/gzip.h>
#include <kj/debug.h>
#include <kj/string.h>

namespace workerd::api::pyodide {

// singleton that owns bundle

const kj::Maybe<jsg::Bundle::Reader> PyodideBundleManager::getPyodideBundle(
    kj::StringPtr version) const {
  return bundles.lockShared()->find(version).map(
      [](const MessageBundlePair& t) { return t.bundle; });
}

kj::Maybe<const jsg::CompiledWasmModuleHolder&> PyodideBundleManager::getPyodideWasmModuleHolder(
    kj::StringPtr version) const {
  return bundles.lockShared()->find(version).map(
      [](const MessageBundlePair& t) -> const jsg::CompiledWasmModuleHolder& {
    return *t.wasmModuleHolder;
  });
}

PyodideBundleManager::MessageBundlePair PyodideBundleManager::makeBundlePair(
    kj::Array<const kj::byte> data) {
  auto wordArray = kj::arrayPtr(
      reinterpret_cast<const capnp::word*>(data.begin()), data.size() / sizeof(capnp::word));
  // We're going to reuse this in the ModuleRegistry for every Python isolate, so set the traversal
  // limit to infinity or else eventually a new Python isolate will fail.
  auto messageReader = kj::heap<capnp::FlatArrayMessageReader>(
      wordArray, capnp::ReaderOptions{.traversalLimitInWords = kj::maxValue})
                           .attach(kj::mv(data));
  auto bundle = messageReader->getRoot<jsg::Bundle>();
  return {
    .messageReader = kj::mv(messageReader),
    .bundle = bundle,
    .wasmModuleHolder = kj::heap<jsg::CompiledWasmModuleHolder>(),
  };
}

void PyodideBundleManager::setPyodideBundleData(
    kj::String version, kj::Array<const kj::byte> data) const {
  auto pair = makeBundlePair(kj::mv(data));
  bundles.lockExclusive()->insert(kj::mv(version), kj::mv(pair));
}

bool PyodideBundleManager::setPyodideBundleDataIfAbsent(
    kj::String version, kj::Array<const kj::byte> data) const {
  auto lock = bundles.lockExclusive();
  if (lock->find(version) != kj::none) {
    return false;
  }
  lock->insert(kj::mv(version), makeBundlePair(kj::mv(data)));
  return true;
}

static uint32_t readToTarget(
    kj::ArrayPtr<const kj::byte> source, uint64_t offset, kj::ArrayPtr<kj::byte> buf) {
  size_t size = source.size();
  if (offset >= size) {
    return 0;
  }
  size_t toCopy = kj::min(buf.size(), size - offset);
  memcpy(buf.begin(), source.begin() + offset, toCopy);
  return toCopy;
}

uint32_t ReadOnlyBuffer::read(jsg::Lock& js, uint64_t offset, kj::Array<kj::byte> buf) {
  return readToTarget(source, offset, buf);
}

uint32_t ReadOnlyBuffer::getSize() {
  return source.size();
}

jsg::Ref<ReadOnlyBuffer> ReadOnlyBuffer::fromBundleDataModule(
    jsg::Lock& js, jsg::Bundle::Reader bundle, kj::StringPtr name) {
  for (auto module: bundle.getModules()) {
    if (module.which() == jsg::Module::DATA && module.getName() == name) {
      return js.alloc<ReadOnlyBuffer>(module.getData().asBytes());
    }
  }
  KJ_FAIL_REQUIRE("Pyodide bundle has no data module with the expected name", name);
}

kj::Array<kj::StringPtr> PyodideMetadataReader::getNames(
    jsg::Lock& js, jsg::Optional<kj::String> maybeExtFilter) {
  auto builder = kj::Vector<kj::StringPtr>(state->moduleInfo.names.size());
  for (auto i: kj::zeroTo(builder.capacity())) {
    KJ_IF_SOME(ext, maybeExtFilter) {
      if (!state->moduleInfo.names[i].endsWith(ext)) {
        continue;
      }
    }
    builder.add(state->moduleInfo.names[i]);
  }
  return builder.releaseAsArray();
}

void PyodideMetadataReader::setCpuLimitNearlyExceededCallback(
    jsg::Lock& js, kj::Array<kj::byte> wasm_memory, uint32_t sig_clock, uint32_t sig_flag) {
  JSG_REQUIRE(
      sig_clock < wasm_memory.size(), RangeError, "sig_clock offset out of bounds for wasm_memory");
  JSG_REQUIRE(
      sig_flag < wasm_memory.size(), RangeError, "sig_flag offset out of bounds for wasm_memory");
  auto clockIdx = static_cast<size_t>(sig_clock);
  auto flagIdx = static_cast<size_t>(sig_flag);
  // This callback has to be implemented in C++ because we don't hold the isolate lock when we call
  // it. It also has to be signal safe since we call it from the cpu time limiter, so index through
  // the raw pointer with a non-throwing bounds check instead of kj::Array::operator[].
  Worker::Isolate::from(js).setCpuLimitNearlyExceededCallback(
      [wasm_memory = kj::mv(wasm_memory), clockIdx, flagIdx]() mutable {
    auto* data = wasm_memory.begin();
    auto size = wasm_memory.size();
    // Set signal handling clock to fire on the next check.
    if (clockIdx < size) {
      data[clockIdx] = 0;
    }
    // Set signal handling to on.
    if (flagIdx < size) {
      data[flagIdx] = 1;
    }
  });
}

kj::Array<uint32_t> PyodideMetadataReader::getSizes(jsg::Lock& js) {
  auto builder = kj::heapArrayBuilder<uint32_t>(state->moduleInfo.names.size());
  for (auto i: kj::zeroTo(builder.capacity())) {
    builder.add(state->moduleInfo.contents[i].size());
  }
  return builder.finish();
}

uint32_t PyodideMetadataReader::read(
    jsg::Lock& js, uint64_t index, uint64_t offset, kj::Array<kj::byte> buf) {
  if (index >= state->moduleInfo.contents.size()) {
    return 0;
  }
  auto& data = state->moduleInfo.contents[index];
  return readToTarget(data, offset, buf);
}

namespace {

class BytesMemorySnapshotSource final: public MemorySnapshotSource {
 public:
  explicit BytesMemorySnapshotSource(kj::Array<kj::byte> bytes): bytes(kj::mv(bytes)) {}

  size_t size() override {
    return bytes.size();
  }

  size_t read(size_t offset, kj::ArrayPtr<kj::byte> buf) override {
    return readToTarget(bytes, offset, buf);
  }

 private:
  kj::Array<kj::byte> bytes;
};

}  // namespace

kj::Own<MemorySnapshotSource> MemorySnapshotSource::fromBytes(kj::Array<kj::byte> bytes) {
  return kj::heap<BytesMemorySnapshotSource>(kj::mv(bytes));
}

uint32_t PyodideMetadataReader::readMemorySnapshot(uint64_t offset, kj::Array<kj::byte> buf) {
  KJ_IF_SOME(snapshot, state->memorySnapshot) {
    return static_cast<uint32_t>(snapshot->read(offset, buf));
  }
  return 0;
}

uint32_t ArtifactBundler::readMemorySnapshot(uint64_t offset, kj::Array<kj::byte> buf) {
  if (inner->existingSnapshot == kj::none) {
    return 0;
  }
  return readToTarget(KJ_REQUIRE_NONNULL(inner->existingSnapshot), offset, buf);
}

const kj::Array<kj::StringPtr> snapshotImports = kj::arr("_pyodide"_kj,
    "_pyodide.docstring"_kj,
    "_pyodide._core_docs"_kj,
    "traceback"_kj,
    "collections.abc"_kj,
    // Asyncio is the really slow one here. In native Python on my machine, `import asyncio` takes ~50
    // ms.
    "asyncio"_kj,
    "inspect"_kj,
    "tarfile"_kj,
    "importlib",
    "importlib.metadata"_kj,
    "re"_kj,
    "shutil"_kj,
    "sysconfig"_kj,
    "importlib.machinery"_kj,
    "pathlib"_kj,
    "site"_kj,
    "tempfile"_kj,
    "typing"_kj,
    "zipfile"_kj);

kj::Array<kj::StringPtr> PyodideMetadataReader::getBaselineSnapshotImports() {
  return kj::heapArray(snapshotImports.begin(), snapshotImports.size());
}

jsg::JsObject PyodideMetadataReader::getCompatibilityFlags(jsg::Lock& js) {
  auto flags = FeatureFlags::get(js);
  auto obj = js.objNoProto();
  auto dynamic = capnp::toDynamic(flags);
  auto schema = dynamic.getSchema();

  for (auto field: schema.getFields()) {
    auto annotations = field.getProto().getAnnotations();

    // Note that disable flags are not exposed.
    for (auto annotation: annotations) {
      if (annotation.getId() == COMPAT_ENABLE_FLAG_ANNOTATION_ID) {
        obj.setReadOnly(
            js, annotation.getValue().getText(), js.boolean(dynamic.get(field).as<bool>()));
      }
    }
  }

  obj.seal(js);
  return obj;
}

kj::Own<PyodideMetadataReader::State> PyodideMetadataReader::State::clone() {
  auto snapshotCopy = memorySnapshot.map([](kj::Own<MemorySnapshotSource>& snapshot) {
    auto bytes = kj::heapArray<kj::byte>(snapshot->size());
    KJ_ASSERT(snapshot->read(0, bytes) == bytes.size());
    return MemorySnapshotSource::fromBytes(kj::mv(bytes));
  });
  auto moduleInfoCopy = moduleInfo.clone();
  return kj::heap<PyodideMetadataReader::State>(kj::str(mainModule), kj::mv(moduleInfoCopy.names),
      kj::mv(moduleInfoCopy.contents), kj::str(pyodideVersion), IsWorkerd(isWorkerdFlag),
      IsTracing(isTracingFlag), SnapshotToDisk(snapshotToDisk),
      CreateBaselineSnapshot(createBaselineSnapshot), kj::mv(snapshotCopy));
}

void PyodideMetadataReader::State::verifyNoMainModuleInVendor() {
  // Verify that we don't have module named after the main module in the `python_modules` subdir.
  // mainModule includes the .py extension, so we need to extract the base name
  kj::ArrayPtr<const char> mainModuleBase = mainModule;
  if (mainModule.endsWith(".py")) {
    mainModuleBase = mainModuleBase.first(mainModuleBase.size() - 3);
  }

  for (auto& name: moduleInfo.names) {
    if (name.startsWith(kj::str("python_modules/", mainModule))) {
      JSG_FAIL_REQUIRE(
          Error, kj::str("Python module python_modules/", mainModule, " clashes with main module"));
    }
    if (name == kj::str("python_modules/", mainModuleBase, "/__init__.py")) {
      JSG_FAIL_REQUIRE(Error,
          kj::str("Python module python_modules/", mainModuleBase,
              "/__init__.py clashes with main module"));
    }
    if (name == kj::str("python_modules/", mainModuleBase, ".so")) {
      JSG_FAIL_REQUIRE(Error,
          kj::str("Python module python_modules/", mainModuleBase, ".so clashes with main module"));
    }
  }
}

const kj::Maybe<kj::Own<const kj::Directory>> DiskCache::NULL_SNAPSHOT_ROOT = kj::none;

void DiskCache::putSnapshot(jsg::Lock& js, kj::String key, kj::Array<kj::byte> data) {
  KJ_IF_SOME(root, snapshotRoot) {
    kj::Path path(key);
    auto file = root->tryOpenFile(path, kj::WriteMode::CREATE | kj::WriteMode::MODIFY);

    KJ_IF_SOME(f, file) {
      f->writeAll(data);
    } else {
      KJ_LOG(ERROR, "DiskCache: Failed to open file", key);
    }
  } else {
    return;
  }
}

}  // namespace workerd::api::pyodide

namespace workerd {

struct PythonSnapshotParsedField {
  PythonSnapshotRelease::Reader pythonSnapshotRelease;
  capnp::StructSchema::Field field;
};

kj::Array<const PythonSnapshotParsedField> makePythonSnapshotFieldTable(
    capnp::StructSchema::FieldList fields) {
  kj::Vector<PythonSnapshotParsedField> table(fields.size());

  for (auto field: fields) {
    bool isPythonField = false;

    for (auto annotation: field.getProto().getAnnotations()) {
      if (annotation.getId() == PYTHON_SNAPSHOT_RELEASE_ANNOTATION_ID) {
        isPythonField = true;
        break;
      }
    }
    if (!isPythonField) {
      continue;
    }

    auto name = field.getProto().getName();
    kj::Maybe<PythonSnapshotRelease::Reader> pythonSnapshotRelease;
    for (auto release: *RELEASES) {
      if (release.getFlagName() == name) {
        pythonSnapshotRelease = release;
        break;
      }
    }
    table.add(PythonSnapshotParsedField{
      .pythonSnapshotRelease = KJ_REQUIRE_NONNULL(pythonSnapshotRelease),
      .field = field,
    });
  }

  return table.releaseAsArray();
}

kj::Maybe<PythonSnapshotRelease::Reader> getPythonSnapshotRelease(
    CompatibilityFlags::Reader featureFlags) {
  uint latestFieldOrdinal = 0;
  kj::Maybe<PythonSnapshotRelease::Reader> result;

  static const auto fieldTable =
      makePythonSnapshotFieldTable(capnp::Schema::from<CompatibilityFlags>().getFields());

  for (auto field: fieldTable) {
    bool isEnabled = capnp::toDynamic(featureFlags).get(field.field).as<bool>();
    if (!isEnabled) {
      continue;
    }

    if (field.pythonSnapshotRelease.getFlagName() == "pythonWorkersDevPyodide") {
      return field.pythonSnapshotRelease;
    }

    // We pick the flag with the highest ordinal value that is enabled and has a
    // pythonSnapshotRelease annotation.
    //
    // The fieldTable is probably ordered by the ordinal anyway, but doesn't hurt to be explicit
    // here.
    if (latestFieldOrdinal < field.field.getIndex()) {
      latestFieldOrdinal = field.field.getIndex();
      result = field.pythonSnapshotRelease;
    }
  }

  return result;
}

kj::String getPythonBundleName(PythonSnapshotRelease::Reader pyodideRelease) {
  if (pyodideRelease.getPyodide() == "dev") {
    return kj::str("dev");
  }
  return kj::str(pyodideRelease.getPyodide(), "_", pyodideRelease.getPyodideRevision(), "_",
      pyodideRelease.getBackport());
}

namespace api::pyodide {

// The Python stdlib packages are extracted at build time and embedded in the Pyodide bundle as a
// PythonPackages capnp message, carried in a data module whose name ends with this segment.
static constexpr kj::StringPtr PACKAGES_MODULE_SUFFIX = "python_packages.bin"_kj;

jsg::Ref<EmbeddedPackagesReader> EmbeddedPackagesReader::fromBundle(
    jsg::Lock& js, jsg::Bundle::Reader bundle) {
  for (auto module: bundle.getModules()) {
    if (module.which() != jsg::Module::DATA) {
      continue;
    }
    kj::StringPtr name = module.getName();
    if (!name.endsWith(PACKAGES_MODULE_SUFFIX)) {
      continue;
    }

    // The data module holds a serialized PythonPackages message. Its bytes live in the
    // process-wide bundle message (word-aligned, since capnp allocates Data on word boundaries),
    // so we can read it in place without copying.
    auto data = module.getData().asBytes();
    auto words = kj::arrayPtr(
        reinterpret_cast<const capnp::word*>(data.begin()), data.size() / sizeof(capnp::word));
    // We're going to reuse this for every Python isolate, so set the traversal
    // limit to infinity or else eventually a new Python isolate will fail.
    auto messageReader = kj::heap<capnp::FlatArrayMessageReader>(
        words, capnp::ReaderOptions{.traversalLimitInWords = kj::maxValue});
    return js.alloc<EmbeddedPackagesReader>(kj::mv(messageReader));
  }

  // No embedded packages (e.g. a newer Pyodide version that bundles the stdlib directly).
  return js.alloc<EmbeddedPackagesReader>(kj::none);
}

kj::Array<PythonPackageFileMetadata> EmbeddedPackagesReader::getFiles(jsg::Lock& js) {
  KJ_IF_SOME(packages, files()) {
    auto files = packages.getFiles();
    auto builder = kj::heapArrayBuilder<PythonPackageFileMetadata>(files.size());
    for (auto file: files) {
      auto size = file.getContents().size();
      KJ_REQUIRE(size <= size_t(int(kj::maxValue)),
          "embedded Python package file is too large to address with an int size", file.getPath(),
          size);
      // installDir/path are kj::StringPtr pointing into the message; only copied when marshaled.
      builder.add(PythonPackageFileMetadata{
        .installDir = file.getInstallDir(),
        .path = file.getPath(),
        .size = static_cast<int>(size),
        .reader = js.alloc<ReadOnlyBuffer>(file.getContents().asBytes()),
      });
    }
    return builder.finish();
  }
  return kj::Array<PythonPackageFileMetadata>();
}

void WorkerFatalReporter::reportFatal(jsg::Lock& js, kj::String error) {
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    kj::runCatchingExceptions([&]() { ioContext.getMetrics().setWorkerFatal(); });
  }
}

void WorkerFatalReporter::reportPythonWorkersInternalError(jsg::Lock& js) {
  KJ_IF_SOME(ioContext, IoContext::tryCurrent()) {
    kj::runCatchingExceptions([&]() { ioContext.getMetrics().setPythonWorkersInternalError(); });
  }
}

}  // namespace api::pyodide

}  // namespace workerd
