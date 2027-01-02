// Copyright (c) 2017-2026 Cloudflare, Inc.
// Licensed under the Apache 2.0 license found in the LICENSE file or at:
//     https://opensource.org/licenses/Apache-2.0

#include "promise-borrow.h"

#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ParentMapContext.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/AST/StmtCXX.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/ASTMatchers/ASTMatchers.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSet.h"

namespace workerd::clang_tidy {
namespace {

using namespace clang;
using namespace clang::ast_matchers;

llvm::StringRef declName(const NamedDecl* decl) {
  return (decl != nullptr && decl->getIdentifier() != nullptr) ? decl->getName()
                                                               : llvm::StringRef();
}

const Expr* stripImplicit(const Expr* expr) {
  while (expr != nullptr) {
    const Expr* next = expr->IgnoreParenImpCasts();
    if (const auto* cleanups = dyn_cast<ExprWithCleanups>(next)) {
      next = cleanups->getSubExpr();
    } else if (const auto* temp = dyn_cast<MaterializeTemporaryExpr>(next)) {
      next = temp->getSubExpr();
    } else if (const auto* bind = dyn_cast<CXXBindTemporaryExpr>(next)) {
      next = bind->getSubExpr();
    }
    if (next == expr) break;
    expr = next;
  }
  return expr;
}

const CXXRecordDecl* canonicalRecord(QualType type) {
  if (type.isNull()) return nullptr;
  return type.getNonReferenceType().getCanonicalType()->getAsCXXRecordDecl();
}

std::string recordQualifiedName(QualType type) {
  const auto* decl = canonicalRecord(type);
  return decl == nullptr ? std::string() : decl->getQualifiedNameAsString();
}

QualType firstTemplateArgType(QualType type) {
  const auto* spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(canonicalRecord(type));
  if (spec == nullptr) return {};
  const auto& args = spec->getTemplateArgs();
  if (args.size() == 0 || args[0].getKind() != TemplateArgument::Type) return {};
  return args[0].getAsType();
}

bool derivesFromRecord(const CXXRecordDecl* decl, llvm::StringRef baseName, int depth = 0) {
  if (decl == nullptr || depth > 16) return false;
  if (decl->getQualifiedNameAsString() == baseName) return true;
  if (!decl->hasDefinition()) return false;
  for (const auto& base: decl->bases()) {
    if (derivesFromRecord(base.getType()->getAsCXXRecordDecl(), baseName, depth + 1)) {
      return true;
    }
  }
  return false;
}

bool isKjPromiseType(QualType type) {
  return recordQualifiedName(type) == "kj::Promise";
}

bool isKjPromiseOrMaybePromise(QualType type) {
  auto name = recordQualifiedName(type);
  if (name == "kj::Promise") return true;
  if (name == "kj::Maybe") return isKjPromiseType(firstTemplateArgType(type));
  return false;
}

bool isHeapBufferOwnerType(QualType type) {
  auto name = recordQualifiedName(type);
  return name == "kj::Array" || name == "kj::Vector" || name == "std::vector";
}

bool isOwningPointerType(QualType type) {
  auto name = recordQualifiedName(type);
  return name == "kj::Own" || name == "kj::Rc" || name == "kj::Arc" || name == "workerd::IoOwn" ||
      name == "workerd::jsg::Ref" || name == "workerd::jsg::IsolateRc" ||
      name == "std::unique_ptr" || name == "std::shared_ptr";
}

bool isOwningPointerOrBufferType(QualType type) {
  return isOwningPointerType(type) || isHeapBufferOwnerType(type) ||
      recordQualifiedName(type) == "kj::String" || recordQualifiedName(type) == "std::basic_string";
}

bool isPtrType(QualType type) {
  auto name = recordQualifiedName(type);
  if (name == "kj::Ptr") return true;
  if (name == "kj::Maybe") return recordQualifiedName(firstTemplateArgType(type)) == "kj::Ptr";
  return false;
}

bool isBorrowViewType(QualType type) {
  if (isPtrType(type)) return true;
  auto name = recordQualifiedName(type);
  return name == "kj::ArrayPtr" || name == "kj::StringPtr" || name == "std::basic_string_view" ||
      name == "std::span" || name == "kj::_::NullableValue";
}

bool isSafeAsyncHandleRecord(const CXXRecordDecl* decl) {
  if (decl == nullptr) return false;
  if (derivesFromRecord(decl, "capnp::Capability::Client") ||
      derivesFromRecord(decl, "capnp::ClientHook") || derivesFromRecord(decl, "capnp::Request") ||
      derivesFromRecord(decl, "capnp::RequestHook") ||
      derivesFromRecord(decl, "workerd::jsg::Object")) {
    return true;
  }
  static const llvm::StringSet<> kSafeHandles = {
    "capnp::Request",
    "capnp::RemotePromise",
    "kj::Promise",
    "kj::ForkedPromise",
    "kj::Canceler",
    "kj::TaskSet",
    "kj::StickyFlag",
    "kj::OneOf",
    "kj::Maybe",
    "workerd::IoContext",
    "workerd::WaitList",
    "workerd::XThreadWaitList",
    "workerd::PromiseCache",
    "workerd::XThreadPromiseCache",
    "edgeworker::PromiseCache",
    "edgeworker::XThreadPromiseCache",
    "edgeworker::CrossThreadChannel",
  };
  return kSafeHandles.contains(decl->getQualifiedNameAsString());
}

bool isStateMachineRecord(const CXXRecordDecl* decl) {
  if (decl == nullptr) return false;
  auto name = decl->getQualifiedNameAsString();
  if (name == "workerd::StateMachine") return true;
  return declName(decl) == "StateMachine" || derivesFromRecord(decl, "workerd::StateMachine");
}

bool isBorrowedPayloadType(QualType type) {
  if (type.isNull()) return true;
  if (type->isReferenceType() || type->isPointerType()) return true;
  return isBorrowViewType(type);
}

bool isRawByteOrPodElement(QualType elem, const ASTContext& ctx) {
  if (elem.isNull()) return false;
  if (elem->isVoidType()) return true;
  if (elem.isConstQualified() || elem->isFunctionType()) return false;
  if (elem->isIncompleteType() || elem->isDependentType()) return false;
  return elem.isTriviallyCopyableType(ctx);
}

bool isMutableBufferParamType(QualType paramType, const ASTContext& ctx) {
  if (paramType.isNull()) return false;
  if (paramType->isPointerType()) {
    return isRawByteOrPodElement(paramType->getPointeeType(), ctx);
  }
  auto name = recordQualifiedName(paramType);
  if (name == "kj::ArrayPtr" || name == "std::span") {
    return isRawByteOrPodElement(firstTemplateArgType(paramType), ctx);
  }
  return false;
}

bool isCheckedParameterBorrowType(QualType paramType, const ASTContext& ctx) {
  if (paramType.isNull()) return false;
  if (isPtrType(paramType) || isMutableBufferParamType(paramType, ctx)) return true;
  if (paramType->isLValueReferenceType()) {
    QualType pointee = paramType.getNonReferenceType();
    if (pointee.isConstQualified()) return false;
    auto name = recordQualifiedName(pointee);
    if (name == "kj::WaitScope" || name == "workerd::jsg::Lock" ||
        name == "workerd::Worker::Lock" || name == "workerd::IoContext") {
      return false;
    }
    return !isSafeAsyncHandleRecord(canonicalRecord(pointee));
  }
  return false;
}

bool isPromiseCombinatorCall(const CallExpr* call) {
  const auto* callee = call->getDirectCallee();
  if (callee == nullptr) return false;
  if (const auto* method = dyn_cast<CXXMethodDecl>(callee)) {
    if (isSafeAsyncHandleRecord(method->getParent()) || isStateMachineRecord(method->getParent())) {
      return true;
    }
    auto parentName = method->getParent()->getQualifiedNameAsString();
    auto methodName = declName(method);
    if ((parentName == "workerd::api::AbortSignal" ||
            parentName == "workerd::api::JsAbortSignal") &&
        (methodName == "maybeCancelWrap" || methodName == "wrap")) {
      return true;
    }
    if (parentName == "kj::Timer" && (methodName == "timeoutAfter" || methodName == "timeoutAt")) {
      return true;
    }
    return false;
  }
  auto fnName = callee->getQualifiedNameAsString();
  static const llvm::StringSet<> kCombinators = {
    "kj::evalNow",
    "kj::evalLater",
    "kj::evalLast",
    "kj::joinPromises",
    "kj::joinPromisesFailFast",
    "kj::race",
    "kj::retryOnDisconnect",
    "kj::mv",
    "kj::get",
    "kj::arr",
    "std::move",
    "kj::_::readMaybe",
    "workerd::api::addNoopDeferredProxy",
    "edgeworker::wrapWithTimeout",
    "edgeworker::makeUncancelable",
    "edgeworker::splitForNotification",
  };
  return kCombinators.contains(fnName);
}

bool exprRetainsThis(const Expr* expr, int depth = 0) {
  if (expr == nullptr || depth > 8) return false;
  expr = stripImplicit(expr);
  if (isa<CXXThisExpr>(expr)) return true;
  if (const auto* unary = dyn_cast<UnaryOperator>(expr); unary && unary->getOpcode() == UO_Deref) {
    return exprRetainsThis(unary->getSubExpr(), depth + 1);
  }
  if (const auto* call = dyn_cast<CXXMemberCallExpr>(expr)) {
    auto mName = declName(call->getMethodDecl());
    if (mName == "addRef" || mName == "clone") {
      return exprRetainsThis(call->getImplicitObjectArgument(), depth + 1);
    }
  }
  if (const auto* call = dyn_cast<CallExpr>(expr)) {
    auto name = declName(call->getDirectCallee());
    if ((name == "mv" || name == "move" || name == "addRef") && call->getNumArgs() == 1) {
      return exprRetainsThis(call->getArg(0), depth + 1);
    }
  }
  if (const auto* construct = dyn_cast<CXXConstructExpr>(expr);
      construct && construct->getNumArgs() == 1) {
    return exprRetainsThis(construct->getArg(0), depth + 1);
  }
  if (const auto* dre = dyn_cast<DeclRefExpr>(expr)) {
    if (const auto* vd = dyn_cast<VarDecl>(dre->getDecl()); vd && vd->hasInit()) {
      return exprRetainsThis(vd->getInit(), depth + 1);
    }
  }
  return false;
}

bool chainSelfAttachesThis(const Expr* expr, int depth = 0) {
  if (expr == nullptr || depth > 12) return false;
  expr = stripImplicit(expr);
  if (const auto* construct = dyn_cast<CXXConstructExpr>(expr);
      construct && construct->getNumArgs() == 1) {
    return chainSelfAttachesThis(construct->getArg(0), depth + 1);
  }
  const auto* call = dyn_cast<CXXMemberCallExpr>(expr);
  if (call == nullptr || call->getMethodDecl() == nullptr) return false;
  if (call->getMethodDecl()->getParent()->getQualifiedNameAsString() != "kj::Promise") {
    return false;
  }
  if (declName(call->getMethodDecl()) == "attach") {
    for (const Expr* arg: call->arguments()) {
      if (exprRetainsThis(arg)) return true;
    }
  }
  return chainSelfAttachesThis(call->getImplicitObjectArgument(), depth + 1);
}

bool methodSelfAttaches(const CXXMethodDecl* method) {
  if (method == nullptr || method->isVirtual()) return false;
  const FunctionDecl* def = nullptr;
  if (!method->hasBody(def) || def == nullptr || def->getBody() == nullptr ||
      isa<CoroutineBodyStmt>(def->getBody())) {
    return false;
  }
  class TopReturnCollector: public RecursiveASTVisitor<TopReturnCollector> {
   public:
    llvm::SmallVector<const ReturnStmt*, 4> returns;
    bool VisitReturnStmt(ReturnStmt* rs) {
      returns.push_back(rs);
      return true;
    }
    bool TraverseLambdaExpr(LambdaExpr*) {
      return true;
    }
    bool TraverseCXXRecordDecl(CXXRecordDecl*) {
      return true;
    }
  } collector;
  collector.TraverseStmt(def->getBody());
  if (collector.returns.empty()) return false;
  for (const ReturnStmt* rs: collector.returns) {
    if (!chainSelfAttachesThis(rs->getRetValue())) return false;
  }
  return true;
}

struct BorrowOrigin {
  enum Kind {
    SAFE,
    STATE_MACHINE_MEMBER,
    STACK_BUFFER,
    UNATTACHED_OWNER,
    TEMP_OWNER,
  } kind = SAFE;
  const VarDecl* binding = nullptr;
  const FieldDecl* member = nullptr;
};

template <typename Derived>
class FunctionBodyVisitor: public RecursiveASTVisitor<Derived> {
 public:
  bool shouldVisitImplicitCode() const {
    return true;
  }
  bool TraverseLambdaExpr(LambdaExpr* lambda) {
    for (Expr* init: lambda->capture_inits()) {
      if (init != nullptr && !this->TraverseStmt(init)) return false;
    }
    return true;
  }
  bool TraverseBlockExpr(BlockExpr*) {
    return true;
  }
  bool TraverseCXXRecordDecl(CXXRecordDecl*) {
    return true;
  }
  bool TraverseDecltypeTypeLoc(DecltypeTypeLoc, bool) {
    return true;
  }
  bool TraverseDecltypeType(DecltypeType*, bool) {
    return true;
  }
  bool TraverseUnaryExprOrTypeTraitExpr(UnaryExprOrTypeTraitExpr*) {
    return true;
  }
  bool TraverseCXXNoexceptExpr(CXXNoexceptExpr*) {
    return true;
  }
  bool TraverseCXXTypeidExpr(CXXTypeidExpr* expr) {
    return !expr->isPotentiallyEvaluated() ||
        RecursiveASTVisitor<Derived>::TraverseCXXTypeidExpr(expr);
  }
};

struct ChainMitigations {
  bool escapes = false;
  bool leavesFullExpr = false;
  llvm::SmallPtrSet<const VarDecl*, 4> attachedVars;
  llvm::SmallPtrSet<const FieldDecl*, 2> attachedMembers;
  llvm::SmallPtrSet<const VarDecl*, 4> cancelerRoots;
};

class FunctionAnalyzer {
 public:
  FunctionAnalyzer(const FunctionDecl* fn, ASTContext& ctx, PromiseBorrowCheck& check)
      : fn(fn),
        ctx(ctx),
        check(check) {
    indexFunction();
  }

  void run();

 private:
  const FunctionDecl* fn;
  ASTContext& ctx;
  PromiseBorrowCheck& check;
  llvm::DenseMap<const VarDecl*, llvm::SmallVector<const DeclRefExpr*, 4>> varUses;
  llvm::SmallPtrSet<const VarDecl*, 4> transferredVars;
  llvm::DenseMap<const ParmVarDecl*, BorrowOrigin> callbackParams;
  const CallExpr* enclosingEvalNow = nullptr;
  llvm::SmallVector<const CallExpr*, 16> candidateCalls;

  void indexFunction();
  void indexEnclosingLambda();
  BorrowOrigin classifyBorrow(const Expr* expr, bool forMutableBuffer, int depth = 0) const;
  BorrowOrigin classifyMemberCall(
      const CXXMemberCallExpr* call, bool forMutableBuffer, int depth) const;
  BorrowOrigin classifyFreeCall(const CallExpr* call, bool forMutableBuffer, int depth) const;
  BorrowOrigin classifyVarRef(const VarDecl* vd, bool forMutableBuffer, int depth) const;
  const FieldDecl* findStateMachineField(const Expr* expr, int depth = 0) const;
  const VarDecl* rootBindingVar(const Expr* expr, int depth = 0) const;
  void recordAttachExpr(const Expr* expr, ChainMitigations& out, int depth = 0) const;
  void recordContinuationCaptures(const Expr* arg, ChainMitigations& out) const;
  void tracePromiseExpr(const Stmt* stmt,
      ChainMitigations& out,
      llvm::SmallPtrSetImpl<const Stmt*>& visited,
      int depth = 0) const;
  void tracePromiseVar(const VarDecl* vd,
      ChainMitigations& out,
      llvm::SmallPtrSetImpl<const Stmt*>& visited,
      int depth) const;
  bool isLocalContainerAwaited(
      const VarDecl* containerVar, llvm::SmallPtrSetImpl<const Stmt*>& visited, int depth) const;
  void checkCall(const CallExpr* call);
  void checkOperand(const Expr* operand,
      SourceLocation loc,
      bool forMutableBuffer,
      const ChainMitigations& mitigations);
};

void FunctionAnalyzer::indexEnclosingLambda() {
  const auto* method = dyn_cast<CXXMethodDecl>(fn);
  if (method == nullptr || !method->getParent()->isLambda()) return;
  auto recordParents = ctx.getParents(*method->getParent());
  if (recordParents.empty()) return;
  const auto* lambda = recordParents[0].get<LambdaExpr>();
  if (lambda == nullptr) return;

  const Stmt* cur = lambda;
  const CallExpr* parentCall = nullptr;
  for (int hops = 0; hops < 8 && cur != nullptr; ++hops) {
    auto parents = ctx.getParents(*cur);
    if (parents.empty()) break;
    const auto* p = parents[0].get<Stmt>();
    if (p == nullptr) break;
    if (isa<ParenExpr, ImplicitCastExpr, ExprWithCleanups, MaterializeTemporaryExpr,
            CXXBindTemporaryExpr, CXXConstructExpr>(p)) {
      cur = p;
      continue;
    }
    parentCall = dyn_cast<CallExpr>(p);
    break;
  }
  if (parentCall == nullptr || parentCall->getDirectCallee() == nullptr) return;

  const auto* callee = parentCall->getDirectCallee();
  if (callee->getQualifiedNameAsString() == "kj::evalNow") {
    enclosingEvalNow = parentCall;
    return;
  }
  if (fn->getNumParams() == 0) return;
  const auto* param0 = fn->getParamDecl(0);
  const auto* memberCall = dyn_cast<CXXMemberCallExpr>(parentCall);
  if (memberCall == nullptr || memberCall->getMethodDecl() == nullptr) return;
  auto methodName = declName(memberCall->getMethodDecl());
  const Expr* receiver = memberCall->getImplicitObjectArgument();
  if (isStateMachineRecord(canonicalRecord(receiver->getType())) &&
      (methodName == "whenActive" || methodName == "whenActiveOr" || methodName == "whenState")) {
    if (const FieldDecl* field = findStateMachineField(receiver)) {
      callbackParams[param0] = {BorrowOrigin::STATE_MACHINE_MEMBER, param0, field};
    }
  }
}

void FunctionAnalyzer::indexFunction() {
  indexEnclosingLambda();
  class Indexer: public FunctionBodyVisitor<Indexer> {
   public:
    FunctionAnalyzer& self;
    explicit Indexer(FunctionAnalyzer& self): self(self) {}

    bool VisitDeclRefExpr(DeclRefExpr* dre) {
      if (const auto* vd = dyn_cast<VarDecl>(dre->getDecl())) {
        self.varUses[vd].push_back(dre);
      }
      return true;
    }

    bool VisitCallExpr(CallExpr* call) {
      auto name = declName(call->getDirectCallee());
      if ((name == "mv" || name == "move" || name == "addRef") && call->getNumArgs() == 1) {
        if (const VarDecl* vd = self.rootBindingVar(call->getArg(0))) {
          self.transferredVars.insert(vd);
        }
      }
      if (const auto* mce = dyn_cast<CXXMemberCallExpr>(call)) {
        auto mName = declName(mce->getMethodDecl());
        if (mName == "addRef" || mName == "clone" || mName == "toOwn") {
          if (const VarDecl* vd = self.rootBindingVar(mce->getImplicitObjectArgument())) {
            self.transferredVars.insert(vd);
          }
        }
      }
      if (isKjPromiseOrMaybePromise(call->getType()) && !isPromiseCombinatorCall(call)) {
        self.candidateCalls.push_back(call);
      }
      return true;
    }
  } indexer(*this);
  indexer.TraverseStmt(fn->getBody());
}

const FieldDecl* FunctionAnalyzer::findStateMachineField(const Expr* expr, int depth) const {
  if (expr == nullptr || depth > 12) return nullptr;
  expr = stripImplicit(expr);
  if (const auto* me = dyn_cast<MemberExpr>(expr)) {
    if (const auto* fd = dyn_cast<FieldDecl>(me->getMemberDecl())) {
      if (isStateMachineRecord(canonicalRecord(fd->getType()))) return fd;
    }
  }
  if (const auto* dre = dyn_cast<DeclRefExpr>(expr)) {
    if (const auto* vd = dyn_cast<VarDecl>(dre->getDecl()); vd && vd->hasInit()) {
      return findStateMachineField(vd->getInit(), depth + 1);
    }
  }
  if (const auto* mce = dyn_cast<CXXMemberCallExpr>(expr)) {
    if (declName(mce->getMethodDecl()) == "_switchSubject") {
      return findStateMachineField(mce->getImplicitObjectArgument(), depth + 1);
    }
  }
  if (const auto* op = dyn_cast<CXXOperatorCallExpr>(expr); op && op->getNumArgs() >= 1 &&
      (op->getOperator() == OO_Star || op->getOperator() == OO_Arrow)) {
    return findStateMachineField(op->getArg(0), depth + 1);
  }
  return nullptr;
}

bool isTemporaryOwnerExpr(const Expr* expr) {
  if (expr == nullptr) return false;
  const Expr* stripped = stripImplicit(expr);
  if (stripped->isGLValue() || !isOwningPointerType(stripped->getType())) return false;
  if (const auto* call = dyn_cast<CallExpr>(stripped)) {
    return !call->isGLValue();
  }
  return isa<CXXTemporaryObjectExpr, CXXConstructExpr>(stripped);
}

BorrowOrigin FunctionAnalyzer::classifyMemberCall(
    const CXXMemberCallExpr* call, bool forMutableBuffer, int depth) const {
  const auto* method = call->getMethodDecl();
  const Expr* obj = call->getImplicitObjectArgument();
  if (method == nullptr || obj == nullptr) return {};
  if (isTemporaryOwnerExpr(obj)) return {BorrowOrigin::TEMP_OWNER, nullptr, nullptr};

  auto name = declName(method);
  if (name == "tryGet" || name == "tryGetUnsafe" || name == "tryGetActiveUnsafe" ||
      name == "tryGetErrorUnsafe" || name == "get" || name == "getUnsafe" ||
      name == "requireActiveUnsafe" || name == "getErrorUnsafe") {
    if (const FieldDecl* field = findStateMachineField(obj)) {
      QualType ret = call->getType();
      if (recordQualifiedName(ret) == "kj::Maybe") ret = firstTemplateArgType(ret);
      if (!isBorrowedPayloadType(ret.getNonReferenceType())) {
        return {BorrowOrigin::STATE_MACHINE_MEMBER, nullptr, field};
      }
    }
  }
  if (name == "get" || name == "getPtr" || name == "addPtrToThis" || name == "asPtr" ||
      name == "asBytes" || name == "asChars" || name == "begin" || name == "data" ||
      name == "slice" || name == "first" || name == "asRef") {
    return classifyBorrow(obj, forMutableBuffer, depth + 1);
  }
  return {};
}

BorrowOrigin FunctionAnalyzer::classifyFreeCall(
    const CallExpr* call, bool forMutableBuffer, int depth) const {
  const auto* fd = call->getDirectCallee();
  if (fd != nullptr && call->getNumArgs() >= 1) {
    auto name = declName(fd);
    if (name == "mv" || name == "move" || name == "fwd" || name == "forward" ||
        name == "arrayPtr" || name == "asBytes") {
      return classifyBorrow(call->getArg(0), forMutableBuffer, depth + 1);
    }
    if (name == "readMaybe") {
      const Expr* arg = stripImplicit(call->getArg(0));
      if (const FieldDecl* field = findStateMachineField(arg)) {
        return {BorrowOrigin::STATE_MACHINE_MEMBER, nullptr, field};
      }
      return classifyBorrow(arg, forMutableBuffer, depth + 1);
    }
  }
  return {};
}

bool isStackBufferType(QualType type) {
  if (type.isNull()) return false;
  QualType canonical = type.getNonReferenceType().getCanonicalType();
  if (canonical->isArrayType() || canonical->isArithmeticType()) return true;
  auto name = recordQualifiedName(canonical);
  return name == "std::array";
}

BorrowOrigin FunctionAnalyzer::classifyVarRef(
    const VarDecl* vd, bool forMutableBuffer, int depth) const {
  if (vd == nullptr) return {};
  if (const auto* pvd = dyn_cast<ParmVarDecl>(vd)) {
    auto it = callbackParams.find(pvd);
    return it != callbackParams.end() ? it->second : BorrowOrigin{};
  }
  if (!vd->hasLocalStorage() || vd->isStaticLocal() || vd->isImplicit()) return {};

  QualType type = vd->getType();
  if (type->isReferenceType() || type->isPointerType() || isBorrowViewType(type) ||
      declName(vd) == "_kj_switch_subject") {
    if (!vd->hasInit()) return {};
    BorrowOrigin inner = classifyBorrow(vd->getInit(), forMutableBuffer, depth + 1);
    if (inner.kind == BorrowOrigin::STATE_MACHINE_MEMBER &&
        (inner.binding == nullptr || declName(inner.binding).starts_with("_"))) {
      inner.binding = vd;
    }
    return inner;
  }

  bool ownedByCurrentFrame = vd->getDeclContext() == fn && !vd->isInitCapture();
  if (forMutableBuffer && ownedByCurrentFrame) {
    if (isHeapBufferOwnerType(type)) {
      return {BorrowOrigin::UNATTACHED_OWNER, vd, nullptr};
    }
    if (isStackBufferType(type)) {
      return {BorrowOrigin::STACK_BUFFER, vd, nullptr};
    }
  }

  if (ownedByCurrentFrame && isOwningPointerType(type) && vd->hasInit()) {
    const Expr* init = stripImplicit(vd->getInit());
    if (const auto* mce = dyn_cast<CXXMemberCallExpr>(init)) {
      if (declName(mce->getMethodDecl()) == "addRef") {
        BorrowOrigin base =
            classifyBorrow(mce->getImplicitObjectArgument(), /*forMutableBuffer=*/false, depth + 1);
        if (base.kind == BorrowOrigin::STATE_MACHINE_MEMBER) {
          return {BorrowOrigin::UNATTACHED_OWNER, vd, nullptr};
        }
      }
    }
  }

  return {};
}

BorrowOrigin FunctionAnalyzer::classifyBorrow(
    const Expr* expr, bool forMutableBuffer, int depth) const {
  if (expr == nullptr || depth > 20) return {};
  expr = stripImplicit(expr);
  if (isTemporaryOwnerExpr(expr)) return {BorrowOrigin::TEMP_OWNER, nullptr, nullptr};

  if (const auto* dre = dyn_cast<DeclRefExpr>(expr)) {
    return classifyVarRef(dyn_cast<VarDecl>(dre->getDecl()), forMutableBuffer, depth);
  }
  if (const auto* unary = dyn_cast<UnaryOperator>(expr)) {
    if (unary->getOpcode() == UO_Deref || unary->getOpcode() == UO_AddrOf) {
      if (const FieldDecl* field = findStateMachineField(unary->getSubExpr())) {
        return {BorrowOrigin::STATE_MACHINE_MEMBER, nullptr, field};
      }
      return classifyBorrow(unary->getSubExpr(), forMutableBuffer, depth + 1);
    }
    return {};
  }
  if (const auto* op = dyn_cast<CXXOperatorCallExpr>(expr)) {
    if (op->getNumArgs() >= 1 &&
        (op->getOperator() == OO_Star || op->getOperator() == OO_Arrow ||
            op->getOperator() == OO_Subscript)) {
      if (isTemporaryOwnerExpr(op->getArg(0))) return {BorrowOrigin::TEMP_OWNER, nullptr, nullptr};
      if (const FieldDecl* field = findStateMachineField(op->getArg(0))) {
        return {BorrowOrigin::STATE_MACHINE_MEMBER, nullptr, field};
      }
      return classifyBorrow(op->getArg(0), forMutableBuffer, depth + 1);
    }
    if (op->getOperator() == OO_Call && op->getNumArgs() >= 1) {
      if (const auto* lambda = dyn_cast<LambdaExpr>(stripImplicit(op->getArg(0)))) {
        if (const auto* compound = dyn_cast_or_null<CompoundStmt>(lambda->getBody())) {
          for (const Stmt* s: compound->body()) {
            if (const auto* rs = dyn_cast<ReturnStmt>(s)) {
              return classifyBorrow(rs->getRetValue(), forMutableBuffer, depth + 1);
            }
          }
        }
      }
    }
    return {};
  }
  if (const auto* stmtExpr = dyn_cast<StmtExpr>(expr)) {
    const auto* compound = stmtExpr->getSubStmt();
    if (compound == nullptr || compound->body_empty()) return {};
    return classifyBorrow(dyn_cast<Expr>(compound->body_back()), forMutableBuffer, depth + 1);
  }
  if (const auto* me = dyn_cast<MemberExpr>(expr)) {
    const auto* fd = dyn_cast<FieldDecl>(me->getMemberDecl());
    if (fd != nullptr && isBorrowedPayloadType(fd->getType())) return {};
    return classifyBorrow(me->getBase(), forMutableBuffer, depth + 1);
  }
  if (const auto* sub = dyn_cast<ArraySubscriptExpr>(expr)) {
    return classifyBorrow(sub->getBase(), forMutableBuffer, depth + 1);
  }
  if (const auto* construct = dyn_cast<CXXConstructExpr>(expr)) {
    if (construct->getNumArgs() >= 1 && isBorrowViewType(construct->getType())) {
      return classifyBorrow(construct->getArg(0), forMutableBuffer, depth + 1);
    }
    return {};
  }
  if (const auto* mce = dyn_cast<CXXMemberCallExpr>(expr)) {
    return classifyMemberCall(mce, forMutableBuffer, depth);
  }
  if (const auto* ce = dyn_cast<CallExpr>(expr)) {
    return classifyFreeCall(ce, forMutableBuffer, depth);
  }
  return {};
}

const VarDecl* FunctionAnalyzer::rootBindingVar(const Expr* expr, int depth) const {
  if (expr == nullptr || depth > 12) return nullptr;
  expr = stripImplicit(expr);
  if (const auto* dre = dyn_cast<DeclRefExpr>(expr)) {
    const auto* vd = dyn_cast<VarDecl>(dre->getDecl());
    if (vd != nullptr && vd->hasLocalStorage() && !isa<ParmVarDecl>(vd) &&
        vd->getType()->isReferenceType() && vd->hasInit() && !declName(vd).starts_with("_")) {
      if (const VarDecl* inner = rootBindingVar(vd->getInit(), depth + 1)) {
        if (!declName(inner).starts_with("_")) return inner;
      }
    }
    return vd;
  }
  if (const auto* me = dyn_cast<MemberExpr>(expr)) {
    return rootBindingVar(me->getBase(), depth + 1);
  }
  if (const auto* unary = dyn_cast<UnaryOperator>(expr);
      unary && (unary->getOpcode() == UO_Deref || unary->getOpcode() == UO_AddrOf)) {
    return rootBindingVar(unary->getSubExpr(), depth + 1);
  }
  if (const auto* op = dyn_cast<CXXOperatorCallExpr>(expr); op && op->getNumArgs() >= 1 &&
      (op->getOperator() == OO_Star || op->getOperator() == OO_Arrow)) {
    return rootBindingVar(op->getArg(0), depth + 1);
  }
  if (const auto* mce = dyn_cast<CXXMemberCallExpr>(expr);
      mce && declName(mce->getMethodDecl()) == "get") {
    return rootBindingVar(mce->getImplicitObjectArgument(), depth + 1);
  }
  if (const auto* stmtExpr = dyn_cast<StmtExpr>(expr)) {
    const auto* compound = stmtExpr->getSubStmt();
    if (compound != nullptr && !compound->body_empty()) {
      return rootBindingVar(dyn_cast<Expr>(compound->body_back()), depth + 1);
    }
  }
  return nullptr;
}

void FunctionAnalyzer::recordAttachExpr(const Expr* expr, ChainMitigations& out, int depth) const {
  if (expr == nullptr || depth > 10) return;
  expr = stripImplicit(expr);
  if (const auto* dre = dyn_cast<DeclRefExpr>(expr)) {
    if (const auto* vd = dyn_cast<VarDecl>(dre->getDecl())) {
      out.attachedVars.insert(vd);
      if (vd->hasInit()) recordAttachExpr(vd->getInit(), out, depth + 1);
    }
    return;
  }
  if (const FieldDecl* field = findStateMachineField(expr)) {
    out.attachedMembers.insert(field);
  }
  if (const auto* unary = dyn_cast<UnaryOperator>(expr);
      unary && (unary->getOpcode() == UO_Deref || unary->getOpcode() == UO_AddrOf)) {
    recordAttachExpr(unary->getSubExpr(), out, depth + 1);
    return;
  }
  if (const auto* op = dyn_cast<CXXOperatorCallExpr>(expr); op && op->getNumArgs() >= 1 &&
      (op->getOperator() == OO_Star || op->getOperator() == OO_Arrow)) {
    recordAttachExpr(op->getArg(0), out, depth + 1);
    return;
  }
  if (const auto* mce = dyn_cast<CXXMemberCallExpr>(expr)) {
    recordAttachExpr(mce->getImplicitObjectArgument(), out, depth + 1);
    return;
  }
  if (const auto* ce = dyn_cast<CallExpr>(expr); ce && ce->getNumArgs() >= 1) {
    recordAttachExpr(ce->getArg(0), out, depth + 1);
    return;
  }
  if (const auto* construct = dyn_cast<CXXConstructExpr>(expr);
      construct && construct->getNumArgs() == 1) {
    recordAttachExpr(construct->getArg(0), out, depth + 1);
  }
}

void FunctionAnalyzer::recordContinuationCaptures(const Expr* arg, ChainMitigations& out) const {
  const auto* lambda = dyn_cast_or_null<LambdaExpr>(stripImplicit(arg));
  if (lambda == nullptr) return;
  for (const LambdaCapture& cap: lambda->captures()) {
    if (cap.getCaptureKind() != LCK_ByCopy || !cap.capturesVariable()) continue;
    const auto* vd = dyn_cast<VarDecl>(cap.getCapturedVar());
    if (vd == nullptr || !isOwningPointerOrBufferType(vd->getType())) continue;
    out.attachedVars.insert(vd);
    if (vd->hasInit()) recordAttachExpr(vd->getInit(), out);
  }
}

bool FunctionAnalyzer::isLocalContainerAwaited(
    const VarDecl* containerVar, llvm::SmallPtrSetImpl<const Stmt*>& visited, int depth) const {
  if (containerVar == nullptr || !containerVar->hasLocalStorage() ||
      isa<ParmVarDecl>(containerVar) || containerVar->isStaticLocal()) {
    return false;
  }
  auto it = varUses.find(containerVar);
  if (it == varUses.end()) return false;
  bool sawAwait = false;
  for (const DeclRefExpr* use: it->second) {
    auto parents = ctx.getParents(*use);
    if (parents.empty()) return false;
    const auto* me = parents[0].get<MemberExpr>();
    if (me == nullptr) return false;
    auto callParents = ctx.getParents(*me);
    if (callParents.empty()) return false;
    const auto* mce = callParents[0].get<CXXMemberCallExpr>();
    if (mce == nullptr || mce->getMethodDecl() == nullptr) return false;
    auto mName = declName(mce->getMethodDecl());
    if (mName == "add" || mName == "push_back" || mName == "size" || mName == "empty") continue;
    if (mName == "releaseAsArray" || mName == "finish" || mName == "onEmpty") {
      ChainMitigations sub;
      tracePromiseExpr(mce, sub, visited, depth + 1);
      if (sub.escapes) return false;
      sawAwait = true;
      continue;
    }
    return false;
  }
  return sawAwait;
}

void FunctionAnalyzer::tracePromiseVar(const VarDecl* vd,
    ChainMitigations& out,
    llvm::SmallPtrSetImpl<const Stmt*>& visited,
    int depth) const {
  auto it = varUses.find(vd);
  if (it == varUses.end()) return;
  for (const DeclRefExpr* use: it->second) {
    tracePromiseExpr(use, out, visited, depth + 1);
  }
}

void FunctionAnalyzer::tracePromiseExpr(const Stmt* stmt,
    ChainMitigations& out,
    llvm::SmallPtrSetImpl<const Stmt*>& visited,
    int depth) const {
  if (stmt == nullptr || depth > 28 || !visited.insert(stmt).second) return;

  auto parents = ctx.getParents(*stmt);
  if (parents.empty()) {
    out.escapes = true;
    return;
  }
  if (const auto* vd = parents[0].get<VarDecl>()) {
    out.leavesFullExpr = true;
    if (vd->hasLocalStorage() && !vd->isStaticLocal()) {
      tracePromiseVar(vd, out, visited, depth + 1);
    } else {
      out.escapes = true;
    }
    return;
  }

  const auto* parent = parents[0].get<Stmt>();
  if (parent == nullptr) {
    out.escapes = true;
    return;
  }
  if (isa<CoawaitExpr, CoyieldExpr>(parent)) return;

  if (isa<ParenExpr, ImplicitCastExpr, ExprWithCleanups, MaterializeTemporaryExpr,
          CXXBindTemporaryExpr, ConditionalOperator, BinaryConditionalOperator>(parent)) {
    tracePromiseExpr(parent, out, visited, depth + 1);
    return;
  }
  if (const auto* unary = dyn_cast<UnaryOperator>(parent);
      unary && unary->getOpcode() == UO_Deref) {
    tracePromiseExpr(unary, out, visited, depth + 1);
    return;
  }
  if (const auto* op = dyn_cast<CXXOperatorCallExpr>(parent)) {
    if (op->getOperator() == OO_Star) {
      tracePromiseExpr(op, out, visited, depth + 1);
      return;
    }
    if (op->getOperator() == OO_Equal && op->getNumArgs() == 2 && op->getArg(0) == stmt) {
      return;
    }
    if (op->getOperator() == OO_Equal && op->getNumArgs() == 2 && op->getArg(1) == stmt) {
      out.leavesFullExpr = true;
      const Expr* lhs = stripImplicit(op->getArg(0));
      if (const auto* dre = dyn_cast<DeclRefExpr>(lhs)) {
        if (const auto* vd = dyn_cast<VarDecl>(dre->getDecl());
            vd && vd->hasLocalStorage() && !vd->isStaticLocal()) {
          tracePromiseVar(vd, out, visited, depth + 1);
          return;
        }
      }
      if (const VarDecl* root = rootBindingVar(lhs)) {
        out.cancelerRoots.insert(root);
      }
      out.escapes = true;
      return;
    }
  }
  if (const auto* construct = dyn_cast<CXXConstructExpr>(parent); construct &&
      construct->getNumArgs() == 1 &&
      (isKjPromiseOrMaybePromise(construct->getType()) ||
          recordQualifiedName(construct->getType()) == "kj::_::NullableValue" ||
          recordQualifiedName(construct->getType()) == "kj::Array")) {
    tracePromiseExpr(construct, out, visited, depth + 1);
    return;
  }
  if (const auto* compound = dyn_cast<CompoundStmt>(parent)) {
    if (!compound->body_empty() && compound->body_back() == stmt) {
      auto cpParents = ctx.getParents(*compound);
      if (!cpParents.empty()) {
        if (const auto* se = cpParents[0].get<StmtExpr>()) {
          tracePromiseExpr(se, out, visited, depth + 1);
          return;
        }
      }
    }
    return;
  }
  if (isa<IfStmt>(parent)) return;

  if (const auto* me = dyn_cast<MemberExpr>(parent)) {
    auto gp = ctx.getParents(*me);
    if (!gp.empty()) {
      if (const auto* mce = gp[0].get<CXXMemberCallExpr>()) {
        const auto* md = mce->getMethodDecl();
        if (md != nullptr) {
          if (isa<CXXConversionDecl>(md)) return;
          auto name = declName(md);
          if (name == "wait" || name == "poll") return;
          if (name == "attach") {
            for (const Expr* arg: mce->arguments()) recordAttachExpr(arg, out);
            tracePromiseExpr(mce, out, visited, depth + 1);
            return;
          }
          if (name == "then" || name == "catch_" || name == "eagerlyEvaluate") {
            for (const Expr* arg: mce->arguments()) recordContinuationCaptures(arg, out);
            tracePromiseExpr(mce, out, visited, depth + 1);
            return;
          }
          if (name == "ignoreResult" || name == "exclusiveJoin" || name == "orDefault" ||
              name == "map") {
            for (const Expr* arg: mce->arguments()) recordContinuationCaptures(arg, out);
            tracePromiseExpr(mce, out, visited, depth + 1);
            return;
          }
        }
      }
    }
  }

  if (const auto* call = dyn_cast<CallExpr>(parent)) {
    for (const Expr* arg: call->arguments()) {
      if (arg == stmt) continue;
      if (isOwningPointerType(arg->getType())) recordAttachExpr(arg, out);
    }
    const auto* callee = call->getDirectCallee();
    if (callee != nullptr) {
      auto name = declName(callee);
      if (name == "mv" || name == "move" || name == "readMaybe" || name == "some" ||
          name == "arr" || name == "addNoopDeferredProxy" || name == "maybeCancelWrap" ||
          name == "waitForDeferredProxy" || name == "timeoutAfter" || name == "timeoutAt" ||
          name == "wrapWithTimeout" || name == "joinPromises" || name == "joinPromisesFailFast" ||
          name == "race" || name == "exclusiveJoin") {
        tracePromiseExpr(call, out, visited, depth + 1);
        return;
      }
      if (const auto* mce = dyn_cast<CXXMemberCallExpr>(call)) {
        auto parentRec = mce->getMethodDecl()->getParent()->getQualifiedNameAsString();
        if (parentRec == "kj::Canceler" && name == "wrap") {
          if (const VarDecl* root = rootBindingVar(mce->getImplicitObjectArgument())) {
            out.cancelerRoots.insert(root);
          }
          tracePromiseExpr(call, out, visited, depth + 1);
          return;
        }
        if ((parentRec == "workerd::api::AbortSignal" ||
                parentRec == "workerd::api::JsAbortSignal") &&
            name == "wrap") {
          tracePromiseExpr(call, out, visited, depth + 1);
          return;
        }
        if (parentRec == "kj::TaskSet" && name == "add") {
          out.leavesFullExpr = true;
          const VarDecl* root = rootBindingVar(mce->getImplicitObjectArgument());
          if (isLocalContainerAwaited(root, visited, depth + 1)) return;
          if (root != nullptr) out.cancelerRoots.insert(root);
          out.escapes = true;
          return;
        }
        if ((name == "add" || name == "push_back") &&
            isLocalContainerAwaited(
                rootBindingVar(mce->getImplicitObjectArgument()), visited, depth + 1)) {
          out.leavesFullExpr = true;
          return;
        }
      }
    }
  }

  if (isa<ReturnStmt>(parent) && enclosingEvalNow != nullptr &&
      !visited.contains(enclosingEvalNow)) {
    tracePromiseExpr(enclosingEvalNow, out, visited, depth + 1);
    return;
  }

  out.escapes = true;
  out.leavesFullExpr = true;
}

void FunctionAnalyzer::checkOperand(const Expr* operand,
    SourceLocation loc,
    bool forMutableBuffer,
    const ChainMitigations& mitigations) {
  BorrowOrigin origin = classifyBorrow(operand, forMutableBuffer);
  if (origin.kind != BorrowOrigin::TEMP_OWNER && !mitigations.escapes) return;
  switch (origin.kind) {
    case BorrowOrigin::SAFE:
      return;
    case BorrowOrigin::STATE_MACHINE_MEMBER:
      if (origin.binding != nullptr &&
          (mitigations.attachedVars.contains(origin.binding) ||
              mitigations.cancelerRoots.contains(origin.binding))) {
        return;
      }
      if (origin.member != nullptr && mitigations.attachedMembers.contains(origin.member)) {
        return;
      }
      check.diag(loc,
          "escaping promise borrows from StateMachine member '%0', which may transition "
          "before the promise settles; attach an owner or cancel with a member inside the state")
          << (origin.member ? declName(origin.member) : "<state>");
      return;
    case BorrowOrigin::STACK_BUFFER:
      check.diag(loc,
          "escaping promise borrows local stack buffer '%0' that will be destroyed when this "
          "function returns")
          << (origin.binding ? declName(origin.binding) : "<buffer>");
      return;
    case BorrowOrigin::UNATTACHED_OWNER:
      if (origin.binding != nullptr &&
          (mitigations.attachedVars.contains(origin.binding) ||
              transferredVars.contains(origin.binding))) {
        return;
      }
      check.diag(loc,
          "escaping promise borrows local owner '%0' without attaching or transferring ownership")
          << (origin.binding ? declName(origin.binding) : "<owner>");
      return;
    case BorrowOrigin::TEMP_OWNER:
      check.diag(loc,
          "escaping promise borrows a temporary owner that is destroyed at the end of the "
          "full-expression; bind and attach it to the promise");
      return;
  }
}

void FunctionAnalyzer::checkCall(const CallExpr* call) {
  const auto* callee = call->getDirectCallee();
  if (callee == nullptr) return;

  ChainMitigations mitigations;
  llvm::SmallPtrSet<const Stmt*, 16> visited;
  tracePromiseExpr(call, mitigations, visited);
  if (!mitigations.escapes && !mitigations.leavesFullExpr) return;

  if (const auto* mce = dyn_cast<CXXMemberCallExpr>(call)) {
    const auto* md = mce->getMethodDecl();
    const Expr* obj = mce->getImplicitObjectArgument();
    if (md != nullptr && obj != nullptr && !md->isStatic() && md->getRefQualifier() != RQ_RValue &&
        !isSafeAsyncHandleRecord(md->getParent()) &&
        !isSafeAsyncHandleRecord(canonicalRecord(obj->getType())) && !methodSelfAttaches(md)) {
      checkOperand(obj, mce->getExprLoc(), /*forMutableBuffer=*/false, mitigations);
    }
  }

  unsigned numParams = callee->getNumParams();
  unsigned numArgs = call->getNumArgs();
  for (unsigned i = 0; i < numParams && i < numArgs; ++i) {
    QualType paramType = callee->getParamDecl(i)->getType();
    if (!isCheckedParameterBorrowType(paramType, ctx)) continue;
    const Expr* arg = call->getArg(i);
    if (isa<CXXDefaultArgExpr>(arg)) continue;
    checkOperand(arg, arg->getBeginLoc(), isMutableBufferParamType(paramType, ctx), mitigations);
  }
}

void FunctionAnalyzer::run() {
  for (const CallExpr* call: candidateCalls) {
    checkCall(call);
  }
}

}  // namespace

void PromiseBorrowCheck::registerMatchers(MatchFinder* Finder) {
  Finder->addMatcher(
      functionDecl(isDefinition(), unless(isExpansionInSystemHeader())).bind("fn"), this);
  Finder->addMatcher(lambdaExpr(unless(isExpansionInSystemHeader())).bind("lambda"), this);
}

void PromiseBorrowCheck::check(const MatchFinder::MatchResult& Result) {
  if (const auto* lambda = Result.Nodes.getNodeAs<LambdaExpr>("lambda")) {
    const auto* op = lambda->getCallOperator();
    if (op == nullptr || op->isDependentContext() || op->getBody() == nullptr) return;
    FunctionAnalyzer analyzer(op, *Result.Context, *this);
    analyzer.run();
    return;
  }
  const auto* fn = Result.Nodes.getNodeAs<FunctionDecl>("fn");
  if (fn == nullptr || fn->isDependentContext() || fn->getBody() == nullptr) return;
  if (const auto* md = dyn_cast<CXXMethodDecl>(fn); md && md->getParent()->isLambda()) return;
  FunctionAnalyzer analyzer(fn, *Result.Context, *this);
  analyzer.run();
}

}  // namespace workerd::clang_tidy
