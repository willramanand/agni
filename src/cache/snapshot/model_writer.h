#ifndef AGNI_SRC_CACHE_SNAPSHOT_MODEL_WRITER_H_
#define AGNI_SRC_CACHE_SNAPSHOT_MODEL_WRITER_H_

#include <set>
#include <string>
#include <vector>

#include "cache/snapshot/binary.h"
#include "cache/snapshot/pointer_lookup.h"
#include "language/capabilities.h"
#include "model/annotation.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/module.h"
#include "model/store_plan.h"
#include "model/type.h"
#include "model/unit.h"

namespace crux::snapshot_internal {

struct AstWriter {
  BinWriter& w;
  const PtrLookup& ptrs;
  bool ok = true;
  std::set<std::string>* touched_modules = nullptr;

  void touch(const std::string& mod);

  void write_unit_ref(const Unit* u);
  void write_mod_ref(const Module* m);
  void write_iface_ref(const Interface* iface);
  void write_fn_ref(const Function* fn);
  void write_struct_ref(const Structure* st);
  void write_enum_ref(const Enumeration* en);
  void write_const_ref(const Constant* c);

  void write_target_pred(const TargetPredicate& p);
  void write_target_preds(const std::vector<TargetPredicate>& v);
  void write_builtin_ann(const BuiltinAnnotation& a);
  void write_builtin_anns(const std::vector<BuiltinAnnotation>& v);
  void write_user_ann(const UserAnnotation& u);
  void write_user_anns(const std::vector<UserAnnotation>& v);

  void write_type_arg(const TypeArgument& a);
  void write_type_args(const TypeArguments& args);
  void write_type(const Type& t);
  void write_opt_type(const OptionalType& ot);

  void write_generic_param(const GenericParam& g);
  void write_generic_params(const std::vector<GenericParam>& v);

  void write_store_plan(const StorePlan& sp);

  void write_instance_call(const InstanceCall& ic);

  void write_opt_expr(const Expr* e);

  void write_match_value_pattern(const MatchValuePattern& vp);

  void write_match_pattern(const MatchPattern& mp);

  void write_match_arm(const MatchArm& arm);

  void write_expr(const Expr& e);

  void write_opt_stmt(const Stmt* s);

  void write_stmt(const Stmt& s);

  void write_receiver_view(const ReceiverView& rv);

  // `as_poll`: `f` is the synthesized poll / next of the async fn being written
  // (its `async_body` is that fn, implied by where it is written).
  void write_function(const Function& f, bool as_poll = false);

  void write_field(const Field& f);

  void write_structure(const Structure& s, bool is_program_owned);

  void write_cap_formulas(const CapFormulas& f);

  void write_enumeration(const Enumeration& e, bool is_program_owned,
                         const std::string* override_module_name = nullptr);

  void write_assoc_type(const AssociatedType& a);

  void write_assoc_const(const AssociatedConst& c);

  void write_unit_blob(const Unit& u, bool allow_bypassed_hops = false);
};

}  // namespace crux::snapshot_internal

#endif  // AGNI_SRC_CACHE_SNAPSHOT_MODEL_WRITER_H_
