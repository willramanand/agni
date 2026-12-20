#ifndef AGNI_SRC_CACHE_SNAPSHOT_MODEL_WRITER_H_
#define AGNI_SRC_CACHE_SNAPSHOT_MODEL_WRITER_H_

#include <set>
#include <string>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/pointer_lookup.h"
#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"

namespace Agni::snapshot_internal {

struct AstWriter {
  BinWriter& w;
  const PtrLookup& ptrs;
  bool ok = true;
  std::set<std::string>* touched_modules = nullptr;

  void Touch(const std::string& mod);

  void WriteUnitRef(const Unit* u);
  void WriteModRef(const Module* m);
  void WriteIfaceRef(const Interface* iface);
  void WriteFnRef(const Function* fn);
  void WriteStructRef(const Structure* st);
  void WriteEnumRef(const Enumeration* en);
  void WriteConstRef(const Constant* c);

  void WriteTargetPred(const TargetPredicate& p);
  void WriteTargetPreds(const std::vector<TargetPredicate>& v);
  void WriteBuiltinAnn(const BuiltinAnnotation& a);
  void WriteBuiltinAnns(const std::vector<BuiltinAnnotation>& v);
  void WriteUserAnn(const UserAnnotation& u);
  void WriteUserAnns(const std::vector<UserAnnotation>& v);

  void WriteTypeArg(const TypeArgument& a);
  void WriteTypeArgs(const TypeArguments& args);
  void WriteType(const Type& t);
  void WriteOptType(const OptionalType& ot);

  void WriteGenericParam(const GenericParam& g);
  void WriteGenericParams(const std::vector<GenericParam>& v);

  void WriteStorePlan(const StorePlan& sp);

  void WriteInstanceCall(const InstanceCall& ic);

  void WriteOptExpr(const Expr* e);

  void WriteMatchValuePattern(const MatchValuePattern& vp);

  void WriteMatchPattern(const MatchPattern& mp);

  void WriteMatchArm(const MatchArm& arm);

  void WriteExpr(const Expr& e);

  void WriteOptStmt(const Stmt* s);

  void WriteStmt(const Stmt& s);

  void WriteReceiverView(const ReceiverView& rv);

  // `as_poll`: `f` is the synthesized poll / next of the async fn being written
  // (its `async_body` is that fn, implied by where it is written).
  void WriteFunction(const Function& f, bool as_poll = false);

  void WriteField(const Field& f);

  void WriteStructure(const Structure& s, bool is_program_owned);

  void WriteCapFormulas(const CapFormulas& f);

  void WriteEnumeration(const Enumeration& e, bool is_program_owned,
                        const std::string* override_module_name = nullptr);

  void WriteAssocType(const AssociatedType& a);

  void WriteAssocConst(const AssociatedConst& c);

  void WriteUnitBlob(const Unit& u, bool allow_bypassed_hops = false);
};

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MODEL_WRITER_H_
