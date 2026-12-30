// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "clang-tidy/ClangTidyCheck.h"
#include "llvm/ADT/DenseSet.h"

#include <utility>

namespace workerd::clang_tidy {

// Flags state stored on the V8 heap—either as a field of a JSG resource type (a class derived
// from jsg::Object), wrapped in jsg::wrapOpaque(), resolved into a jsg::Promise<T>, or captured
// by a jsg::Promise::then() / catch_() continuation—that only the thread of an IoContext may
// touch.
//
// A resource is destroyed, and its members with it, on whichever thread holds the isolate lock
// at the time: the garbage collector's, or the one that drains the isolate's deferred
// destruction queue. An embedder may lock one isolate from several threads, so that need not be
// the thread of the IoContext the resource was made in, which meanwhile runs I/O without the
// lock. Two kinds of member are unsafe there:
//
// - Non-atomic shared ownership: a kj::Rc<T>, or a kj::Own<T> of a kj::Refcounted T. When I/O
//   code holds another reference, the two threads update the count without synchronization, and
//   a lost update frees the object while a reference to it remains.
// - KJ async and I/O objects: promises, Canceler, TaskSet, streams, HTTP clients and services,
//   WebSockets and Cap'n Proto clients. These belong to the event loop of the thread that made
//   them. (DISALLOW_KJ_IO_DESTRUCTORS_SCOPE catches some of these at runtime, when a test happens
//   to destroy one during garbage collection.)
//
// The check looks through kj::Maybe, kj::OneOf, kj::Array, kj::Vector, kj::HashMap and other
// library containers, into structs held by value, and into objects held by an exclusive
// kj::Own or by a jsg::IsolateRc, which changes its count only under the isolate lock. Behind a
// kj::Arc or a kj::Own of a kj::AtomicRefcounted, whose counts are safe from any thread, it looks
// only for async objects, since the last reference may be dropped on any thread. It stops at
// IoOwn and IoPtr, which hand destruction back to the IoContext's thread, and at jsg::Ref and
// other jsg handles. A kj::Rc or kj::Own of a resource is flagged: only a jsg::Ref releases one
// under the lock.
//
// A hazard is reported at the resource's field (with a note at the member inside a struct that
// holds it, since whether a struct is safe depends on how the resource holds it), or at the
// offending call/argument for V8-heap call-site checks. Fields or call sites known to be safe
// carry `// NOLINT(jsg-thread-bound-member)` with the reason.
//
// Raw pointers, references and the captures of kj::Function are not inspected.
class ThreadBoundMemberCheck: public clang::tidy::ClangTidyCheck {
 public:
  ThreadBoundMemberCheck(clang::StringRef Name, clang::tidy::ClangTidyContext* Context)
      : ClangTidyCheck(Name, Context) {}

  void registerMatchers(clang::ast_matchers::MatchFinder* Finder) override;
  void check(const clang::ast_matchers::MatchFinder::MatchResult& Result) override;
  void onStartOfTranslationUnit() override;

 private:
  void checkWrapOpaque(const clang::CallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkPromiseThen(
      const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkPromiseResolve(
      const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkLockResolvedPromise(
      const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkLockOpaque(
      const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkLockEvalNow(
      const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkAwaitIo(const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkAwaitJs(const clang::CXXMemberCallExpr* call, const clang::FunctionDecl* enclosingFunc);
  void checkResource(const clang::CXXRecordDecl* resource);

  // The resource fields and members already reported in this translation unit, so that a
  // resource matched more than once is reported once.
  llvm::DenseSet<std::pair<const clang::FieldDecl*, const clang::FieldDecl*>> reported;
  // Call-site locations and nested member sites already reported for V8-heap opaque values and
  // promise continuations.
  llvm::DenseSet<std::pair<clang::SourceLocation, const clang::FieldDecl*>> reportedCalls;
};

}  // namespace workerd::clang_tidy
