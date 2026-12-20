#ifndef AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_H_
#define AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_H_

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "base/StringHash.hpp"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/references.h"
#include "language/Capabilities.hpp"
#include "model/Annotation.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/Span.hpp"

namespace Agni::snapshot_internal {

Function* ResolveUnitFn(Unit& u, const SnapFnRef& ref);

struct AstReader {
  BinReader& r;
  StdSnapshotUnitFixups* fixups = nullptr;
  // Direct resolver used when decoding Program-level tables (where all live
  // units already exist).
  const StringUnorderedMap<size_t>* live_by_mod = nullptr;
  Program* live_program = nullptr;

  SnapUnitRef ReadUnitRef();
  SnapIfaceRef ReadIfaceRef();
  SnapFnRef ReadFnRef(bool* wrapped = nullptr);
  SnapStructRef ReadStructRef();
  SnapEnumRef ReadEnumRef();
  SnapConstRef ReadConstRef();

  Unit* ResolveUnit(const SnapUnitRef& ref) const;
  std::pair<Unit*, const Interface*> ResolveIface(
      const SnapIfaceRef& ref) const;
  Function* ResolveFn(const SnapFnRef& ref) const;
  const Structure* ResolveStruct(const SnapStructRef& ref) const;
  const Enumeration* ResolveEnum(const SnapEnumRef& ref) const;
  const Constant* ResolveConst(const SnapConstRef& ref) const;

  void ReadTargetPred(TargetPredicate& p);
  void ReadTargetPreds(std::vector<TargetPredicate>& v);
  void ReadBuiltinAnn(BuiltinAnnotation& a);
  void ReadBuiltinAnns(std::vector<BuiltinAnnotation>& v);
  void ReadUserAnn(UserAnnotation& u);
  void ReadUserAnns(std::vector<UserAnnotation>& v);

  void ReadTypeArg(TypeArgument& a);
  std::shared_ptr<const TypeArguments> ReadTypeArgs();
  void ReadType(Type& t, bool own_traits);
  void ReadOptType(OptionalType& ot);

  void ReadGenericParam(GenericParam& g);
  void ReadGenericParams(std::vector<GenericParam>& v);

  StorePlan ReadStorePlan();

  std::pair<SnapFnRef, std::vector<Type>> ReadInstanceCallRaw();

  E ReadOptExpr();

  void ReadMatchValuePattern(MatchValuePattern& vp);

  std::shared_ptr<MatchPattern> ReadMatchPattern();

  void ReadMatchArm(MatchArm& arm);

  void ReadExpr(Expr& e);

  S ReadOptStmt();

  void ReadStmt(Stmt& s);

  void ReadReceiverView(ReceiverView& rv);

  // `as_poll`: `f` is an async fn's inline poll / next (write_function).
  void ReadFunction(Function& f, bool as_poll = false);

  void ReadField(Field& f);

  void ReadStructure(Structure& s, bool is_program_owned, size_t struct_idx,
                     Unit* fallback_std_unit = nullptr);

  void ReadCapFormulas(CapFormulas& f, size_t param_count);

  void ReadEnumeration(Enumeration& e, bool is_program_owned, size_t enum_idx);

  void ReadAssocType(AssociatedType& a);

  void ReadAssocConst(AssociatedConst& c);

  void ReadUnitBlob(Module& m, std::vector<Span>& inactive_spans);
};

}  // namespace Agni::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_H_
