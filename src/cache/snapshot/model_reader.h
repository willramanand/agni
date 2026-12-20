#ifndef AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_H_
#define AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_H_

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "base/string_hash.h"
#include "cache/snapshot/binary.h"
#include "cache/snapshot/references.h"
#include "language/capabilities.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/program.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/unit.h"
#include "source/span.h"

namespace crux::snapshot_internal {

Function* resolve_unit_fn(Unit& u, const SnapFnRef& ref);

struct AstReader {
  BinReader& r;
  StdSnapshotUnitFixups* fixups = nullptr;
  // Direct resolver used when decoding Program-level tables (where all live
  // units already exist).
  const StringUnorderedMap<size_t>* live_by_mod = nullptr;
  Program* live_program = nullptr;

  SnapUnitRef read_unit_ref();
  SnapIfaceRef read_iface_ref();
  SnapFnRef read_fn_ref(bool* wrapped = nullptr);
  SnapStructRef read_struct_ref();
  SnapEnumRef read_enum_ref();
  SnapConstRef read_const_ref();

  Unit* resolve_unit(const SnapUnitRef& ref) const;
  std::pair<Unit*, const Interface*> resolve_iface(
      const SnapIfaceRef& ref) const;
  Function* resolve_fn(const SnapFnRef& ref) const;
  const Structure* resolve_struct(const SnapStructRef& ref) const;
  const Enumeration* resolve_enum(const SnapEnumRef& ref) const;
  const Constant* resolve_const(const SnapConstRef& ref) const;

  void read_target_pred(TargetPredicate& p);
  void read_target_preds(std::vector<TargetPredicate>& v);
  void read_builtin_ann(BuiltinAnnotation& a);
  void read_builtin_anns(std::vector<BuiltinAnnotation>& v);
  void read_user_ann(UserAnnotation& u);
  void read_user_anns(std::vector<UserAnnotation>& v);

  void read_type_arg(TypeArgument& a);
  std::shared_ptr<const TypeArguments> read_type_args();
  void read_type(Type& t, bool own_traits);
  void read_opt_type(OptionalType& ot);

  void read_generic_param(GenericParam& g);
  void read_generic_params(std::vector<GenericParam>& v);

  StorePlan read_store_plan();

  std::pair<SnapFnRef, std::vector<Type>> read_instance_call_raw();

  E read_opt_expr();

  void read_match_value_pattern(MatchValuePattern& vp);

  std::shared_ptr<MatchPattern> read_match_pattern();

  void read_match_arm(MatchArm& arm);

  void read_expr(Expr& e);

  S read_opt_stmt();

  void read_stmt(Stmt& s);

  void read_receiver_view(ReceiverView& rv);

  // `as_poll`: `f` is an async fn's inline poll / next (write_function).
  void read_function(Function& f, bool as_poll = false);

  void read_field(Field& f);

  void read_structure(Structure& s, bool is_program_owned, size_t struct_idx,
                      Unit* fallback_std_unit = nullptr);

  void read_cap_formulas(CapFormulas& f, size_t param_count);

  void read_enumeration(Enumeration& e, bool is_program_owned, size_t enum_idx);

  void read_assoc_type(AssociatedType& a);

  void read_assoc_const(AssociatedConst& c);

  void read_unit_blob(Module& m, std::vector<Span>& inactive_spans);
};

}  // namespace crux::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MODEL_READER_H_
