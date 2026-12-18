// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>

#include <kj/string.h>

namespace workerd {

// Records the JavaScript built-ins of the current context, and the names of its globals, to find
// what code that runs afterwards changed. The per-isolate bootstrap audits itself with one in
// debug builds: what its scripts leave in the context is what user code sees, and a zygote's
// startup snapshot carries it into every Worker restored from it.
//
// The rules the bootstrap's scripts are held to:
//  1. A script does not change a JavaScript built-in. For every object reachable from the
//     ECMAScript globals (Array, Promise, Math, ...) through property values, accessor functions
//     and prototypes, it does not add, remove or redefine a property, replace the prototype or
//     make the object non-extensible. This holds for workerd's scripts and the embedder's. A
//     script that needs a built-in calls it through `primordials`, and puts what it defines on
//     its own objects.
//  2. A workerd script adds or removes a global only if the global is listed in
//     INSTALLED_GLOBALS in per-isolate-bootstrap-audit.c++. A global is an own property of the
//     global object or of an object on its prototype chain, up to Object.prototype. A script
//     that defines a new global adds its name to the list. The embedder's scripts are not held
//     to this rule: they install globals workerd does not know.
//
// A failure names what changed, one change per line and at most 20, such as
// "Array.prototype.foo: added" or "Promise: prototype replaced".
//
// What is recorded:
//  * For rule 1, each built-in's prototype, its extensibility and each own property's
//    descriptor. Any difference is a change.
//  * For rule 2, the own property names. Only names are compared: reading the descriptor of a
//    lazy data property would instantiate it. So a global that was replaced is not found.
//
// No accessor is called, and a property changed and then restored is not found.
//
// The bootstrap records the context before its first script runs, and checks it once, when the
// post-snapshot phase ends. It checks the globals before the embedder's scripts run. A context
// restored from a zygote's snapshot runs no script, so it is not checked: the zygote's own context
// was. Recording, checking and collecting the record take about 80 ms in a debug build, so a
// process audits each configuration only until one context passes: see runPerIsolateBootstrap()
// in per-isolate-bootstrap.h.
//
// Holds a strong handle: destroy it under the isolate lock.
class PerIsolateBootstrapAudit final {
 public:
  // Whether the per-isolate bootstrap audits itself.
#ifdef KJ_DEBUG
  static constexpr bool ENABLED = true;
#else
  static constexpr bool ENABLED = false;
#endif

  // Records the current context.
  explicit PerIsolateBootstrapAudit(jsg::Lock& js);

  // Describes each change since construction, one per line, or kj::none if there were none.
  kj::Maybe<kj::String> findChanges(jsg::Lock& js);

  // As findChanges(), for the built-ins or the globals alone.
  kj::Maybe<kj::String> findBuiltinChanges(jsg::Lock& js);
  kj::Maybe<kj::String> findGlobalChanges(jsg::Lock& js);

  // Throw if findBuiltinChanges() or findGlobalChanges() finds a change.
  void checkBuiltins(jsg::Lock& js);
  void checkGlobals(jsg::Lock& js);

 private:
  enum class Scope { ALL, BUILTINS, GLOBALS };
  kj::Maybe<kj::String> findChanges(jsg::Lock& js, Scope scope);
  jsg::JsRef<jsg::JsFunction> findChangesFn;
};

}  // namespace workerd
