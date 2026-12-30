// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "stable-visit.h"

#include "clang/AST/ExprCXX.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/StmtCXX.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"

namespace workerd::clang_tidy {
namespace {

using FieldSet = llvm::SmallPtrSet<const clang::FieldDecl*, 4>;

// Collects the fields of `this` that `stmt` names, as `field`, `this->field` or `field.sub`, also
// through local variables, following each one's initializer (so a KJ_IF_SOME or KJ_CASE_ONEOF
// binding counts as naming the Maybe or OneOf it came from).
class FieldCollector: public clang::RecursiveASTVisitor<FieldCollector> {
 public:
  explicit FieldCollector(FieldSet& fields): fields(fields) {}

  bool VisitMemberExpr(clang::MemberExpr* member) {
    if (const auto* field = llvm::dyn_cast<clang::FieldDecl>(member->getMemberDecl())) {
      if (llvm::isa<clang::CXXThisExpr>(member->getBase()->IgnoreParenImpCasts())) {
        fields.insert(field);
      }
    }
    return true;
  }

  bool VisitDeclRefExpr(clang::DeclRefExpr* ref) {
    if (auto* var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl())) {
      if (var->hasLocalStorage() && !llvm::isa<clang::ParmVarDecl>(var) &&
          seen.insert(var).second) {
        if (auto* init = var->getInit()) TraverseStmt(init);
      }
    }
    return true;
  }

  // Don't look into lambdas: their bodies are not part of the condition.
  bool TraverseLambdaExpr(clang::LambdaExpr*) {
    return true;
  }

 private:
  FieldSet& fields;
  llvm::SmallPtrSet<const clang::VarDecl*, 8> seen;
};

void collectFields(const clang::Stmt* stmt, FieldSet& fields) {
  if (stmt == nullptr) return;
  FieldCollector(fields).TraverseStmt(const_cast<clang::Stmt*>(stmt));
}

bool isAutogateRead(const clang::FunctionDecl* callee) {
  return callee->getQualifiedNameAsString() == "workerd::util::Autogate::isEnabled";
}

// Finds what a helper's body reads: an autogate, and `this`.
class HelperReads: public clang::RecursiveASTVisitor<HelperReads> {
 public:
  bool readsAutogate = false;
  // Whether it reads state that can change: `this`, or a mutable static or global.
  bool readsThis = false;

  bool VisitCallExpr(clang::CallExpr* call) {
    if (const auto* callee = call->getDirectCallee(); callee != nullptr && isAutogateRead(callee)) {
      readsAutogate = true;
    }
    return true;
  }
  bool VisitCXXThisExpr(clang::CXXThisExpr*) {
    readsThis = true;
    return true;
  }
  // A mutable static or global can change as `this` can.
  bool VisitDeclRefExpr(clang::DeclRefExpr* ref) {
    if (const auto* var = llvm::dyn_cast<clang::VarDecl>(ref->getDecl())) {
      if (var->hasGlobalStorage() && !var->getType().isConstQualified() && !var->isConstexpr()) {
        readsThis = true;
      }
    }
    return true;
  }
};

bool isConstantCondition(const clang::Expr* cond, clang::ASTContext& ctx);

// Whether `cond` cannot change while the process runs: built with `!`, `&&` and `||` from
// constants, and calls with constant arguments to util::Autogate::isEnabled() or to static helpers
// that read an autogate and neither `this` nor a mutable static or global.
bool isStableCondition(const clang::Expr* cond, clang::ASTContext& ctx) {
  if (cond == nullptr) return false;
  cond = cond->IgnoreParenImpCasts();
  if (const auto* unary = llvm::dyn_cast<clang::UnaryOperator>(cond)) {
    return unary->getOpcode() == clang::UO_LNot && isStableCondition(unary->getSubExpr(), ctx);
  }
  if (const auto* binary = llvm::dyn_cast<clang::BinaryOperator>(cond)) {
    return binary->isLogicalOp() && isStableCondition(binary->getLHS(), ctx) &&
        isStableCondition(binary->getRHS(), ctx);
  }
  if (isConstantCondition(cond, ctx)) return true;
  const auto* call = llvm::dyn_cast<clang::CallExpr>(cond);
  if (call == nullptr || call->getDirectCallee() == nullptr) return false;
  const auto* callee = call->getDirectCallee();
  // State passed in, as `gated(open)`, `gated(*this)` or `isEnabled(key)`, can change.
  for (const auto* arg: call->arguments()) {
    if (arg->isValueDependent() || !arg->isEvaluatable(ctx)) return false;
  }
  if (isAutogateRead(callee)) return true;
  if (const auto* method = llvm::dyn_cast<clang::CXXMethodDecl>(callee)) {
    if (!method->isStatic()) return false;
  }
  // Look at the template's own body too: an instantiation drops the discarded branch of an
  // `if constexpr`, so one that returns a constant may not show the gate the others read.
  HelperReads reads;
  const clang::FunctionDecl* bodies[] = {callee, callee->getTemplateInstantiationPattern()};
  for (const auto* function: bodies) {
    if (function != nullptr && function->hasBody()) {
      reads.TraverseStmt(function->getBody());
    }
  }
  return reads.readsAutogate && !reads.readsThis;
}

// A guard: the condition under which a visit runs, and what it names.
struct Guard {
  const clang::Stmt* condition;
  FieldSet fields;
};

bool isConstantCondition(const clang::Expr* cond, clang::ASTContext& ctx) {
  if (cond == nullptr) return true;
  if (cond->isValueDependent() || cond->isTypeDependent()) return false;
  bool result;
  return cond->EvaluateAsBooleanCondition(result, ctx);
}

// Collects the statements in `stmt` that leave it and skip what follows it: a return or throw
// outside a lambda, or a break or continue whose loop or switch is not inside `stmt`.
class ExitCollector: public clang::RecursiveASTVisitor<ExitCollector> {
 public:
  std::vector<const clang::Stmt*> exits;

  bool VisitReturnStmt(clang::ReturnStmt* stmt) {
    exits.push_back(stmt);
    return true;
  }
  bool VisitCXXThrowExpr(clang::CXXThrowExpr* expr) {
    exits.push_back(expr);
    return true;
  }
  bool VisitBreakStmt(clang::BreakStmt* stmt) {
    if (breakTargets == 0) exits.push_back(stmt);
    return true;
  }
  bool VisitContinueStmt(clang::ContinueStmt* stmt) {
    if (loops == 0) exits.push_back(stmt);
    return true;
  }

  bool TraverseLambdaExpr(clang::LambdaExpr*) {
    return true;
  }
  bool TraverseSwitchStmt(clang::SwitchStmt* stmt) {
    ++breakTargets;
    bool result = RecursiveASTVisitor::TraverseSwitchStmt(stmt);
    --breakTargets;
    return result;
  }

#define WD_TRAVERSE_LOOP(Type)                                                                     \
  bool Traverse##Type(clang::Type* stmt) {                                                         \
    ++breakTargets;                                                                                \
    ++loops;                                                                                       \
    bool result = RecursiveASTVisitor::Traverse##Type(stmt);                                       \
    --loops;                                                                                       \
    --breakTargets;                                                                                \
    return result;                                                                                 \
  }
  WD_TRAVERSE_LOOP(ForStmt)
  WD_TRAVERSE_LOOP(WhileStmt)
  WD_TRAVERSE_LOOP(DoStmt)
  WD_TRAVERSE_LOOP(CXXForRangeStmt)
#undef WD_TRAVERSE_LOOP

 private:
  int breakTargets = 0;
  int loops = 0;
};

void addIfGuard(const clang::IfStmt* ifStmt, clang::ASTContext& ctx, std::vector<Guard>& guards) {
  if (ifStmt->isConstexpr() || isConstantCondition(ifStmt->getCond(), ctx)) return;
  Guard guard{ifStmt->getCond(), {}};
  collectFields(ifStmt->getInit(), guard.fields);
  if (const auto* var = ifStmt->getConditionVariableDeclStmt()) collectFields(var, guard.fields);
  collectFields(ifStmt->getCond(), guard.fields);
  guards.push_back(std::move(guard));
}

// The conditions that decide whether `stmt` runs, from the innermost out to `function`'s body, or
// out to `stop` when it is given.
std::vector<Guard> guardsOf(const clang::Stmt* stmt,
    const clang::FunctionDecl* function,
    clang::ASTContext& ctx,
    const clang::Stmt* stop = nullptr) {
  std::vector<Guard> guards;
  clang::DynTypedNode node = clang::DynTypedNode::create(*stmt);
  while (node.get<clang::Stmt>() == nullptr || node.get<clang::Stmt>() != stop) {
    auto parents = ctx.getParents(node);
    if (parents.empty()) break;
    const auto& parent = parents[0];
    if (parent.get<clang::FunctionDecl>() == function || parent.get<clang::LambdaExpr>() ||
        (parent.get<clang::Decl>() != nullptr && !parent.get<clang::VarDecl>())) {
      break;
    }
    const auto* child = node.get<clang::Stmt>();
    if (const auto* ifStmt = parent.get<clang::IfStmt>()) {
      if (child != nullptr && (child == ifStmt->getThen() || child == ifStmt->getElse())) {
        addIfGuard(ifStmt, ctx, guards);
      }
    } else if (const auto* cond = parent.get<clang::ConditionalOperator>()) {
      if (child != cond->getCond() && !isConstantCondition(cond->getCond(), ctx)) {
        Guard guard{cond->getCond(), {}};
        collectFields(cond->getCond(), guard.fields);
        guards.push_back(std::move(guard));
      }
    } else if (const auto* binary = parent.get<clang::BinaryOperator>()) {
      if (binary->isLogicalOp() && child == binary->getRHS()) {
        Guard guard{binary->getLHS(), {}};
        collectFields(binary->getLHS(), guard.fields);
        guards.push_back(std::move(guard));
      }
    } else if (const auto* switchStmt = parent.get<clang::SwitchStmt>()) {
      if (child == switchStmt->getBody()) {
        Guard guard{switchStmt->getCond(), {}};
        collectFields(switchStmt->getInit(), guard.fields);
        if (const auto* var = switchStmt->getConditionVariableDeclStmt()) {
          collectFields(var, guard.fields);
        }
        collectFields(switchStmt->getCond(), guard.fields);
        guards.push_back(std::move(guard));
      }
    } else if (const auto* forStmt = parent.get<clang::ForStmt>()) {
      if (child == forStmt->getBody() && !isConstantCondition(forStmt->getCond(), ctx)) {
        Guard guard{forStmt->getCond(), {}};
        collectFields(forStmt->getInit(), guard.fields);
        collectFields(forStmt->getCond(), guard.fields);
        guards.push_back(std::move(guard));
      }
    } else if (const auto* whileStmt = parent.get<clang::WhileStmt>()) {
      if (child == whileStmt->getBody() && !isConstantCondition(whileStmt->getCond(), ctx)) {
        Guard guard{whileStmt->getCond(), {}};
        collectFields(whileStmt->getCond(), guard.fields);
        guards.push_back(std::move(guard));
      }
    } else if (const auto* compound = parent.get<clang::CompoundStmt>()) {
      // An earlier statement that can leave, as `if (cond) return;` or a KJ_IF_SOME or
      // KJ_SWITCH_ONEOF case that returns, guards it with the conditions that lead to the exit.
      for (const auto* sibling: compound->body()) {
        if (sibling == child) break;
        ExitCollector collector;
        collector.TraverseStmt(const_cast<clang::Stmt*>(sibling));
        for (const auto* exit: collector.exits) {
          for (auto& guard: guardsOf(exit, function, ctx, sibling)) {
            guards.push_back(std::move(guard));
          }
        }
      }
    }
    // A range-for over the member is not a condition on it.
    node = parent;
  }
  return guards;
}

}  // namespace

void StableVisitCheck::registerMatchers(clang::ast_matchers::MatchFinder* Finder) {
  using namespace clang::ast_matchers;

  auto gcVisitor = cxxRecordDecl(hasName("::workerd::jsg::GcVisitor"));
  auto visitorExpr = expr(hasType(references(gcVisitor)));
  // Any function that is handed the visitor: visitForGc(), jsgVisitForGc(), and helpers they call.
  // jsg's own implementation is left out.
  auto visitForGc = functionDecl(hasAnyParameter(hasType(references(gcVisitor))),
      unless(hasAncestor(namespaceDecl(hasName("::workerd::jsg")))), isDefinition())
                        .bind("function");

  // `visitor.visit(member)`, `visitor.visitAll(member)`.
  Finder->addMatcher(
      cxxMemberCallExpr(callee(cxxMethodDecl(hasAnyName("visit", "visitAll"), ofClass(gcVisitor))),
          hasAncestor(visitForGc))
          .bind("visit"),
      this);
  // `member.visitForGc(visitor)`, `member->visitForGc(visitor)`.
  Finder->addMatcher(cxxMemberCallExpr(callee(cxxMethodDecl(hasName("visitForGc"))),
                         hasAnyArgument(ignoringParenImpCasts(
                             declRefExpr(to(parmVarDecl(hasType(references(gcVisitor))))))),
                         hasAncestor(visitForGc))
                         .bind("forward"),
      this);
}

void StableVisitCheck::check(const clang::ast_matchers::MatchFinder::MatchResult& Result) {
  const auto* function = Result.Nodes.getNodeAs<clang::FunctionDecl>("function");
  const clang::CXXMemberCallExpr* call = Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("visit");
  FieldSet visited;
  if (call != nullptr) {
    for (const auto* arg: call->arguments()) collectFields(arg, visited);
  } else {
    call = Result.Nodes.getNodeAs<clang::CXXMemberCallExpr>("forward");
    if (call == nullptr) return;
    collectFields(call->getImplicitObjectArgument(), visited);
  }
  if (visited.empty() || function == nullptr) return;

  for (const auto& guard: guardsOf(call, function, *Result.Context)) {
    if (isStableCondition(llvm::dyn_cast<clang::Expr>(guard.condition), *Result.Context)) {
      continue;
    }
    for (const auto* field: visited) {
      if (!guard.fields.contains(field)) {
        diag(call->getExprLoc(),
            "visitForGc visits '%0' under a condition that does not depend on it; if the "
            "condition changes while the object still holds '%0', its handles stay traced with "
            "nothing visiting them: make them strong before the condition changes, or "
            "hold them in a kj::Maybe or kj::OneOf and test that")
            << field->getName() << call->getSourceRange();
        diag(guard.condition->getBeginLoc(), "condition is here", clang::DiagnosticIDs::Note);
        return;
      }
    }
  }
}

}  // namespace workerd::clang_tidy
