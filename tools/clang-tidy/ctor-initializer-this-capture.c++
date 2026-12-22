// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "ctor-initializer-this-capture.h"

#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "clang/Lex/Lexer.h"
#include "llvm/ADT/StringExtras.h"

using namespace clang;
using namespace clang::ast_matchers;

namespace workerd::clang_tidy {

namespace {

// The lambda expression that `S` calls directly, as in `[&]() { ... }()`.
const LambdaExpr* directlyCalledLambda(const Stmt& S) {
  if (const auto* Call = dyn_cast<CXXOperatorCallExpr>(&S)) {
    if (Call->getOperator() == OO_Call && Call->getNumArgs() > 0) {
      return dyn_cast<LambdaExpr>(Call->getArg(0)->IgnoreUnlessSpelledInSource());
    }
    return nullptr;
  }
  // Inside a template, a call to a lambda can stay an unresolved CallExpr whose callee is the
  // lambda itself.
  if (const auto* Call = dyn_cast<CallExpr>(&S)) {
    if (const Expr* Callee = Call->getCallee()) {
      return dyn_cast<LambdaExpr>(Callee->IgnoreUnlessSpelledInSource());
    }
  }
  return nullptr;
}

// The lambda called by `S`, if its captures are only used during the call. A coroutine can resume
// after the call returns, so a lambda that is one doesn't qualify.
const LambdaExpr* immediatelyInvokedLambda(const Stmt& S) {
  const LambdaExpr* Lambda = directlyCalledLambda(S);
  if (Lambda == nullptr || isa_and_nonnull<CoroutineBodyStmt>(Lambda->getBody())) return nullptr;
  return Lambda;
}

// Whether `Init` evaluates to the object under construction itself: `this` or `*this`.
bool isThisObject(const Expr* Init) {
  if (Init == nullptr) return false;
  const Expr* E = Init->IgnoreUnlessSpelledInSource();
  if (const auto* Deref = dyn_cast<UnaryOperator>(E)) {
    if (Deref->getOpcode() != UO_Deref) return false;
    E = Deref->getSubExpr()->IgnoreUnlessSpelledInSource();
  }
  return isa<CXXThisExpr>(E);
}

// Whether `Capture` copies the object under construction: `*this` or `self = *this`. The copy reads
// every member when the lambda is created, however short-lived the lambda is.
bool copiesThisObject(const LambdaCapture& Capture) {
  if (Capture.getCaptureKind() == LCK_StarThis) return true;
  if (!Capture.capturesVariable()) return false;
  const auto* Var = dyn_cast<VarDecl>(Capture.getCapturedVar());
  return Var != nullptr && Var->isInitCapture() && !Var->getType()->isReferenceType() &&
      isThisObject(Var->getInit()) &&
      !isa<CXXThisExpr>(Var->getInit()->IgnoreUnlessSpelledInSource());
}

// Whether the operand of `S` is never evaluated, so that no lambda in it is ever created.
bool hasUnevaluatedOperand(const Stmt& S) {
  if (const auto* Typeid = dyn_cast<CXXTypeidExpr>(&S)) return !Typeid->isPotentiallyEvaluated();
  return isa<CXXNoexceptExpr, UnaryExprOrTypeTraitExpr>(S);
}

// Describes what `Init` initializes, for the diagnostic: a member name or a base class type. The
// type is spelled as in the source, so that a template and its instantiations give the same name
// and clang-tidy can merge their diagnostics, except that a type spelled over several lines is put
// on one.
std::string initializedName(const CXXCtorInitializer& Init, const ASTContext& Context) {
  if (const FieldDecl* Member = Init.getAnyMember()) {
    return Member->getNameAsString();
  }
  if (const TypeSourceInfo* Type = Init.getTypeSourceInfo()) {
    auto Range = CharSourceRange::getTokenRange(Type->getTypeLoc().getSourceRange());
    llvm::StringRef Written =
        Lexer::getSourceText(Range, Context.getSourceManager(), Context.getLangOpts());
    // A type that comes from a macro may have no text of its own.
    if (Written.empty()) return Type->getType().getAsString(Context.getPrintingPolicy());
    llvm::SmallVector<llvm::StringRef> Words;
    llvm::SplitString(Written, Words);
    return llvm::join(Words, " ");
  }
  return "<unknown>";
}

}  // namespace

void CtorInitializerThisCaptureCheck::registerMatchers(MatchFinder* Finder) {
  // Implicit initializers cannot contain a lambda written in the constructor, so only written ones
  // are inspected. Template patterns and their instantiations are both matched, since a capture
  // default may only resolve to a `this` capture once instantiated; clang-tidy merges the
  // resulting duplicate diagnostics.
  Finder->addMatcher(cxxConstructorDecl(forEachConstructorInitializer(
                         cxxCtorInitializer(isWritten()).bind("init"))),
      this);
}

void CtorInitializerThisCaptureCheck::check(const MatchFinder::MatchResult& Result) {
  const auto* Init = Result.Nodes.getNodeAs<CXXCtorInitializer>("init");
  if (Init == nullptr || Init->getInit() == nullptr) return;
  checkExpr(Init->getInit(), initializedName(*Init, *Result.Context));
}

void CtorInitializerThisCaptureCheck::checkExpr(const Stmt* S, llvm::StringRef InitializedName) {
  if (S == nullptr || hasUnevaluatedOperand(*S)) return;

  if (const LambdaExpr* Invoked = immediatelyInvokedLambda(*S)) {
    // The lambda does not outlive the call, so its own captures are harmless unless they copy the
    // object, but a lambda it creates may still escape. Its capture initializers and the call's
    // arguments are evaluated in the initializer, too.
    for (const LambdaCapture& Capture: Invoked->captures()) {
      if (copiesThisObject(Capture)) {
        reportCapture(*Invoked, Capture, InitializedName);
        break;
      }
    }
    for (const Stmt* Child: S->children()) {
      const auto* ChildExpr = dyn_cast_or_null<Expr>(Child);
      if (ChildExpr != nullptr && ChildExpr->IgnoreUnlessSpelledInSource() == Invoked) {
        for (const Stmt* LambdaChild: Invoked->children()) {
          checkExpr(LambdaChild, InitializedName);
        }
      } else {
        checkExpr(Child, InitializedName);
      }
    }
    return;
  }

  if (const auto* Lambda = dyn_cast<LambdaExpr>(S)) {
    checkLambda(*Lambda, InitializedName);
    return;
  }

  for (const Stmt* Child: S->children()) {
    checkExpr(Child, InitializedName);
  }
}

void CtorInitializerThisCaptureCheck::checkLambda(
    const LambdaExpr& Lambda, llvm::StringRef InitializedName) {
  for (const LambdaCapture& Capture: Lambda.captures()) {
    bool CapturesObject = Capture.capturesThis();
    if (!CapturesObject && Capture.capturesVariable()) {
      const auto* Var = dyn_cast<VarDecl>(Capture.getCapturedVar());
      CapturesObject = Var != nullptr && Var->isInitCapture() && isThisObject(Var->getInit());
    }
    if (!CapturesObject) continue;

    reportCapture(Lambda, Capture, InitializedName);
    // One diagnostic per lambda.
    break;
  }

  // The body needs no check: a lambda in it can only capture `this` if this one does, too. The
  // capture initializers run in the constructor initializer, so a lambda in them captures `this`
  // on its own.
  for (const LambdaCapture& Capture: Lambda.captures()) {
    if (!Capture.capturesVariable()) continue;
    if (const auto* Var = dyn_cast<VarDecl>(Capture.getCapturedVar());
        Var != nullptr && Var->isInitCapture()) {
      checkExpr(Var->getInit(), InitializedName);
    }
  }
}

void CtorInitializerThisCaptureCheck::reportCapture(
    const LambdaExpr& Lambda, const LambdaCapture& Capture, llvm::StringRef InitializedName) {
  if (Capture.isImplicit()) {
    diag(Lambda.getCaptureDefaultLoc(),
        "lambda in the initializer of '%0' implicitly captures 'this' through its capture "
        "default before the object is fully constructed; create the lambda in the constructor "
        "body instead")
        << InitializedName << Lambda.getIntroducerRange();
  } else {
    diag(Capture.getLocation(),
        "lambda in the initializer of '%0' captures 'this' before the object is fully "
        "constructed; create the lambda in the constructor body instead")
        << InitializedName << Lambda.getIntroducerRange();
  }
}

}  // namespace workerd::clang_tidy
