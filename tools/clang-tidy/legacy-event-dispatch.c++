// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "legacy-event-dispatch.h"

#include "clang/AST/Decl.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "llvm/ADT/StringSwitch.h"

namespace workerd::clang_tidy {

void LegacyEventDispatchCheck::registerMatchers(clang::ast_matchers::MatchFinder* Finder) {
  using namespace clang::ast_matchers;

  auto eventTarget = cxxRecordDecl(hasName("::workerd::api::EventTarget"));
  auto bridge =
      cxxRecordDecl(hasAnyName("::workerd::api::JsEventTarget", "::workerd::api::JsEvent"));

  auto legacyMethod =
      cxxMethodDecl(hasAnyName("dispatchEventImpl", "getHandlerCount", "getHandlerNames",
                        "removeAllHandlers", "enableWarningOnSpecialEvents"),
          ofClass(eventTarget))
          .bind("method");

  // hasAncestor() walks through lambdas defined inside these members as well.
  Finder->addMatcher(cxxMemberCallExpr(callee(legacyMethod),
                         unless(hasAncestor(cxxMethodDecl(ofClass(anyOf(eventTarget, bridge))))))
                         .bind("call"),
      this);

  auto movingEvent =
      cxxRecordDecl(hasAnyName("::workerd::api::Event", "::workerd::api::CustomEvent",
                        "::workerd::api::MessageEvent", "::workerd::api::CloseEvent",
                        "::workerd::api::ErrorEvent", "::workerd::api::PromiseRejectionEvent",
                        "::workerd::api::OpenEvent"))
          .bind("event");

  // jsg::Lock::alloc<T>(), jsg::Lock::allocAccounted<T>() and the free function
  // jsg::alloc<T>() all take the allocated type as their first template argument.
  auto allocOfMovingEvent =
      functionDecl(anyOf(cxxMethodDecl(hasAnyName("alloc", "allocAccounted"),
                             ofClass(cxxRecordDecl(hasName("::workerd::jsg::Lock")))),
                       hasName("::workerd::jsg::alloc")),
          hasTemplateArgument(0, refersToType(hasDeclaration(movingEvent))));

  // An event class's own members (its JavaScript constructor) allocate it.
  Finder->addMatcher(
      callExpr(callee(allocOfMovingEvent),
          unless(hasAncestor(cxxMethodDecl(ofClass(anyOf(bridge, equalsBoundNode("event")))))))
          .bind("alloc"),
      this);
}

void LegacyEventDispatchCheck::check(const clang::ast_matchers::MatchFinder::MatchResult& Result) {
  if (const auto* call = Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("call")) {
    const auto* method = Result.Nodes.getNodeAs<clang::CXXMethodDecl>("method");
    if (method == nullptr) return;
    llvm::StringRef name = method->getName();
    llvm::StringRef replacement = llvm::StringSwitch<llvm::StringRef>(name)
                                      .Case("dispatchEventImpl", "dispatch")
                                      .Case("getHandlerCount", "getListenerCount")
                                      .Case("getHandlerNames", "getListenerTypes")
                                      .Case("removeAllHandlers", "removeAllListeners")
                                      .Default(name);
    // Point at the member name so a NOLINT on that line suppresses the report.
    diag(call->getExprLoc(),
        "direct call of EventTarget::%0(); use JsEventTarget::%1(), so that the event "
        "implementation can be selected")
        << name << replacement << call->getSourceRange();
    return;
  }

  if (const auto* alloc = Result.Nodes.getNodeAs<clang::CallExpr>("alloc")) {
    const auto* event = Result.Nodes.getNodeAs<clang::CXXRecordDecl>("event");
    if (event == nullptr) return;
    // Point at the `alloc` token so a NOLINT on that line suppresses the report.
    diag(alloc->getCallee()->getExprLoc(),
        "direct allocation of %0; use a JsEvent factory, so that the event implementation can "
        "be selected")
        << event->getName() << alloc->getSourceRange();
  }
}

}  // namespace workerd::clang_tidy
