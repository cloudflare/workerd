// Copyright (c) 2025 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/io/compatibility-date.capnp.h>
#include <workerd/jsg/jsg.h>
#include <workerd/jsg/module-source.h>
#include <workerd/jsg/modules.capnp.h>

#include <kj/map.h>

namespace workerd {

// Every bootstrap script, workerd's or the embedder's, is named with this prefix, which V8 reports
// as its resource name in messages and stack traces.
constexpr kj::StringPtr PER_ISOLATE_SCRIPT_ORIGIN_PREFIX = "workerd:per-isolate/"_kj;

// Bootstrap scripts contributed by the embedder: a bundle built with wd_ts_script_bundle() and an
// `embedder_prefix`, so that every script in it is named under that prefix (e.g.
// "embedder/main"). Its entry point, `<prefix>main`, runs after workerd's own `main`, as part of
// the same bootstrap: the embedder's scripts share the require() cache and the pseudo-globals,
// and can require() workerd's bootstrap scripts. workerd's scripts cannot require() the
// embedder's.
//
// The bundle is a compile-time constant, so construct one instance per process and return it from
// Worker::Api::getEmbedderBootstrap(). The constructor checks the bundle, throwing if a script is
// named outside the prefix, if the prefix overlaps workerd's script names, or if the entry point
// is missing.
class EmbedderBootstrap {
 public:
  // `prefix` must be non-empty and end with '/'.
  EmbedderBootstrap(jsg::Bundle::Reader bundle, kj::StringPtr prefix);
  KJ_DISALLOW_COPY_AND_MOVE(EmbedderBootstrap);

  kj::StringPtr getPrefix() const {
    return prefix;
  }
  kj::StringPtr getEntryPoint() const {
    return entryPoint;
  }

  // Whether `specifier`, after normalization, names a script in the embedder's namespace, whether
  // or not the bundle has it.
  bool isInNamespace(kj::StringPtr specifier) const {
    return specifier.startsWith(prefix);
  }

  kj::Maybe<jsg::Module::Reader> tryGetScript(kj::StringPtr specifier) const;

 private:
  kj::String prefix;
  kj::String entryPoint;
  // Keys and values point into the bundle.
  kj::HashMap<kj::StringPtr, jsg::Module::Reader> scripts;
};

// Runs the main phase of the per-isolate bootstrap scripts from the compiled-in
// PER_ISOLATE_BUNDLE. runPostSnapshotBootstrap() then runs the rest. Nothing in the
// main phase may depend on compatibility flags: nativeOps('bootstrap').getCompatFlags() throws
// until runPostSnapshotBootstrap() starts.
//
// Must be called within a V8 context scope, after JSG global setup is complete
// but before any user code evaluation.
//
// On a context built from scratch this runs the bootstrap scripts: the entry
// point script named "main" is loaded via a minimal synchronous require()
// mechanism. The require() and nativeOps() functions (see per-isolate-native-ops.h)
// are passed to each script as parameters of the function V8's CompileFunction
// wraps it in, not via globalThis. Scripts can install properties on globalThis;
// those become visible to user code.
//
// On a context deserialized from a startup snapshot the scripts' effects are
// already in the context, and running them again would install a second set of
// classes beside the one the zygote's top-level code captured. Instead the
// bootstrap state is rebuilt from the object the zygote pinned into the snapshot
// (jsg::SnapshotArtifact::bootstrapStateIndex), which V8 hands out once; the
// isolate's `embedder` must then be the zygote's.
//
// The bootstrap state (the require() cache, the native ops objects) is heap-allocated and stored
// in the context's BOOTSTRAP_STATE embedder data slot, so that require() remains
// usable for lazy evaluation after runPerIsolateBootstrap() returns. The state
// refers to `embedder` and `moduleSource`, which must outlive the context.
//
// `moduleSource`, if given, provides the storage V8 reads the scripts' source from, in place of
// the compiled-in bytes; see jsg/module-source.h.
//
// `auditFlags`, if given, are the flags runPostSnapshotBootstrap() will be passed. In a debug
// build, a context built from scratch is then audited: runPostSnapshotBootstrap() fails if the
// scripts changed a built-in or a global they may not (see per-isolate-bootstrap-audit.h). The
// scripts do the same in every context with the same flags, embedder and autogates, so once one
// such context has passed the audit, the process audits no other. That keeps the audit's cost,
// about 80 ms per context in a debug build, from adding up in a test that creates many isolates.
//
// Throws kj::Exception on failure (compilation errors, missing scripts, cycles).
// This is fatal for isolate creation since these are runtime-owned scripts.
void runPerIsolateBootstrap(jsg::Lock& js,
    kj::Maybe<const EmbedderBootstrap&> embedder = kj::none,
    const jsg::ModuleSource* moduleSource = nullptr,
    kj::Maybe<CompatibilityFlags::Reader> auditFlags = kj::none);

// Runs the post-snapshot phase, on the context runPerIsolateBootstrap() set up: workerd's
// "main-post" script, which installs what depends on compatibility flags, then the embedder's
// entry point, if any. Then removes the WeakRef globals unless `flags` enables them. From its
// start, nativeOps('bootstrap').getCompatFlags() returns the flags `flags` enables.
//
// Must be called within a V8 context scope, before any user code evaluation.
//
// Throws kj::Exception on failure, as runPerIsolateBootstrap() does.
void runPostSnapshotBootstrap(jsg::Lock& js, CompatibilityFlags::Reader flags);

// Throws a JavaScript Error unless runPostSnapshotBootstrap() has started on the current context.
// A native op whose result depends on compatibility flags calls this first, so that nothing in
// the main phase can call it. `op` names the op in the error message.
void requirePostSnapshotPhase(jsg::Lock& js, kj::StringPtr op);

// Cleans up the per-isolate bootstrap state stored in the context's embedder data.
// Must be called before the context is destroyed (e.g., from disposeContext()).
void cleanupPerIsolateBootstrap(jsg::Lock& js, v8::Local<v8::Context> context);

// Zygote only (preparing a startup snapshot): bundles the bootstrap's JS-held state
// (require(), the embedder's require() if any, nativeOps(), primordials, the
// autogates object, the require() cache, the native ops objects) into one object, pins
// it into the snapshot and records the index in
// jsg::SnapshotArtifact::bootstrapStateIndex, then releases the C++ bootstrap
// state exactly as cleanupPerIsolateBootstrap() does.
void stashPerIsolateBootstrapForSnapshot(jsg::Lock& js, v8::Local<v8::Context> context);

// Returns a Maybe<JsValue> with the named bootstrap module export if it exists, or
// kj::none if it does not. The module must have already been instantiated/required
// as part of the per-isolate bootstrap process. This is used by the worker runtime
// to access the bootstrap modules from C++ code. Typically, the export should be
// an object, but there's always the possibility it could be any JS value type.
// The caller is responsible for checking the type. Embedder scripts are looked up
// by their full prefixed specifier.
kj::Maybe<jsg::JsValue> tryGetBootstrapExport(jsg::Lock& js, kj::StringPtr specifier);

// Returns the exports of the named bootstrap module of workerd's, first loading it, as the
// bootstrap's require() does, if nothing has required it yet. For a module that the bootstrap
// loads only on first use. Loading runs the module's script, which can throw.
jsg::JsValue requireBootstrapExport(jsg::Lock& js, kj::StringPtr specifier);

// Returns the function property `name` of the named bootstrap module export, which
// must be a frozen object, or kj::none if the module was not required or the property
// is not a function. The function is cached per context, so later lookups of the same
// name skip the property get.
kj::Maybe<jsg::JsFunction> tryGetBootstrapFunction(
    jsg::Lock& js, kj::StringPtr specifier, kj::StringPtr name);

// Makes `exports` the exports of the bootstrap module `specifier`, as though the module had been
// required, so that a test can define classes that the deserializer finds by their
// deserializeInfo.
void setBootstrapExportForTest(jsg::Lock& js, kj::StringPtr specifier, jsg::JsValue exports);

}  // namespace workerd
