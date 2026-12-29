// Copyright (c) 2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include <workerd/jsg/jsg.h>
#include <workerd/jsg/jsvalue.h>

#include <kj/common.h>
#include <kj/string.h>

namespace workerd {

// Native ops: what the per-isolate bootstrap's scripts need from C++, in objects of native
// functions that they get with the `nativeOps(name)` pseudo-global, as Node.js's internal scripts
// get theirs with internalBinding(name). Each set of ops serves one area, such as `url` or
// `events`, and is named after it. src/per_isolate/per_isolate-env.d.ts declares the members of
// each.
//
// In each context, nativeOps() creates a set's object the first time a script asks for it, with no
// prototype, freezes it, and returns that object every time after. A context restored from a
// startup snapshot keeps the objects that were created before the snapshot was taken, so an object
// holds only what a snapshot can carry: functions and other V8 values, never a pointer to C++
// state. Create its functions with setNativeOp() or a helper of per-isolate-native-ops.c++, which
// register their callbacks as external references for the snapshot.
//
// NEVER assume that user code cannot reach a native op. Used as intended, the bootstrap never
// hands user code nativeOps(), an ops object or an op, but a vulnerability elsewhere, such as a
// sandbox escape or a bootstrap script that leaks one, could. So write the native side of every op
// as though user code calls it directly, with any receiver and any arguments, any number of
// times, inside a request or outside one:
// * Check every argument, and the receiver if the op uses it, before using it, and reject what
//   the op doesn't accept with a JavaScript exception (JSG_REQUIRE, under jsg::liftKj). Never rely
//   on a precondition that the bootstrap's caller meets but the op doesn't check, such as an
//   argument's type, a length or range, or an object being one the op made. The types in
//   per_isolate-env.d.ts describe how the bootstrap calls an op, not what the op may assume.
// * Finish every step that can run JavaScript (a conversion to string, a getter, a Proxy trap)
//   before taking a pointer into memory that JavaScript owns, such as an ArrayBuffer's backing
//   store, which that JavaScript could detach or resize.
// * Whatever it is called with, an op may throw, but must not crash the process, read or write
//   memory it doesn't own, or reach state that belongs to another Worker or request. The one
//   exception is nativeOps('fuzzilli'), whose op crashes the process on purpose and exists only in
//   builds with WORKERD_FUZZILLI.
struct NativeOps {
  // The name a script passes to nativeOps().
  kj::StringPtr name;
  // Adds the members of the object to `ops`, a new object with no prototype, in the current
  // context. nativeOps() freezes `ops` afterwards.
  void (*initialize)(jsg::Lock& js, jsg::JsObject ops);
};

// workerd's native ops, but for nativeOps('bootstrap'), which reaches the bootstrap's own state and
// is defined in per-isolate-bootstrap.c++.
kj::ArrayPtr<const NativeOps> getPerIsolateNativeOps();

// Adds to `ops` a method named `name` that calls `callback`: a function that can't be called as a
// constructor and can have side effects.
void setNativeOp(
    jsg::Lock& js, jsg::JsObject ops, kj::StringPtr name, v8::FunctionCallback callback);

// Like setNativeOp(), but gives the function `data`, which `callback` reads with
// jsg::callbackData(). A startup snapshot keeps the data with the function, so it must hold in
// every isolate that the snapshot starts, as a number that the isolate's type fixes does.
void setNativeOp(jsg::Lock& js,
    jsg::JsObject ops,
    kj::StringPtr name,
    v8::FunctionCallback callback,
    jsg::JsValue data);

}  // namespace workerd
