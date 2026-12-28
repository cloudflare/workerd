// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#pragma once

#include "clang-tidy/ClangTidyCheck.h"

namespace workerd::clang_tidy {

// Flags calls returning `kj::Promise<T>` (or `kj::Maybe<kj::Promise<T>>`) whose promise escapes
// the current stack frame while borrowing storage whose lifetime is not tied to the promise:
//
//   1. StateMachine borrows: a receiver or mutable borrow argument projected out of a
//      `StateMachine` member field (which can transition to another state while the outer object
//      stays alive, as in `ReadableStreamInternalController::PipeLocked::tryPumpTo()`), unless an
//      owner derived from that state binding is attached to the promise chain or the promise is
//      wrapped/owned by a `kj::Canceler`, `kj::TaskSet`, or `kj::Promise` member inside that same
//      state value.
//   2. Unattached derived owners: a local shared/exclusive owner (e.g. `auto src = state.addRef()`)
//      derived from a `StateMachine` borrow whose promise escapes without attaching or transferring
//      that owner.
//   3. Temporary owners: calling an escaping `kj::Promise`-returning method on a temporary owning
//      smart pointer (`kj::heap<T>()->run()`, `x.addRef()->run()`, `getRc()->run()`), which is
//      destroyed at the end of the full-expression before the promise settles.
//   4. Stack output buffers: passing a local stack array or address of a local stack variable as a
//      mutable pointer or mutable `kj::ArrayPtr` buffer argument (such as `tryRead(buf, ...)`) to
//      an escaping `kj::Promise` call, or an unattached local `kj::Array` heap buffer.
//
// Promises consumed locally (`co_await`, `.wait()`, `.poll()`, or a non-escaping local
// `kj::TaskSet` / promise container awaited before returning) and borrows forwarded from the
// enclosing promise-returning function's own parameters are allowed.
class PromiseBorrowCheck: public clang::tidy::ClangTidyCheck {
 public:
  PromiseBorrowCheck(clang::StringRef Name, clang::tidy::ClangTidyContext* Context)
      : ClangTidyCheck(Name, Context) {}

  bool isLanguageVersionSupported(const clang::LangOptions& LangOpts) const override {
    return LangOpts.CPlusPlus17;
  }
  std::optional<clang::TraversalKind> getCheckTraversalKind() const override {
    return clang::TK_AsIs;
  }
  void registerMatchers(clang::ast_matchers::MatchFinder* Finder) override;
  void check(const clang::ast_matchers::MatchFinder::MatchResult& Result) override;
};

}  // namespace workerd::clang_tidy
