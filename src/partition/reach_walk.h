#ifndef AGNI_SRC_PARTITION_REACH_WALK_H_
#define AGNI_SRC_PARTITION_REACH_WALK_H_

#include <string_view>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Interface.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/reachability.h"

namespace Agni {

namespace reach_internal {
template <class OnName>
bool CollectConcreteNominalsImpl(const Type& t, OnName&& on_name) {
  // Fast-path primitive leaf types (i32, u64, bool, void, ...): never in
  // structures/enumerations.
  if (t.form == Type::Named && !t.element && !t.error && !t.params) {
    const std::string_view sv = t.name.str();
    if (sv.empty() ||
        (sv[0] != '(' && sv.find('.') == std::string_view::npos)) {
      return false;
    }
    if (!(t.traits && t.traits->parametric)) {
      on_name(sv);
      return false;
    }
    return true;
  }
  bool parametric = t.form == Type::Parameter ||
                    (t.traits && t.traits->parametric) ||
                    (t.form == Type::Array && t.length_expr != nullptr);
  if (t.element && CollectConcreteNominalsImpl(*t.element, on_name)) {
    parametric = true;
  }
  if (t.error && CollectConcreteNominalsImpl(*t.error, on_name)) {
    parametric = true;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (CollectConcreteNominalsImpl(p, on_name)) {
        parametric = true;
      }
    }
  }
  if (!parametric && t.form == Type::Named && !t.name.empty() &&
      t.name != "void") {
    on_name(std::string_view(t.name.str()));
  }
  return parametric;
}

template <class OnFn>
void ForEachDynConformanceMethod(const Program& program, const Expr& e,
                                 OnFn&& on_fn) {
  if (e.kind != Expr::Cast || !e.dyn_interface || e.args.empty() ||
      !e.args[0] || !e.args[0]->type.element) {
    return;
  }
  const Type& concrete = *e.args[0]->type.element;
  if (concrete.form != Type::Named || TypeMentionsAnyParameter(concrete)) {
    return;
  }
  std::string_view key = concrete.name.str();
  if (program.structures) {
    if (const auto s = program.structures->find(concrete.name);
        s != program.structures->end() && s->second->instance_of) {
      key = s->second->instance_of->type.name.str();
    }
  }
  if (program.enumerations) {
    if (const auto en = program.enumerations->find(concrete.name);
        en != program.enumerations->end() && en->second->instance_of) {
      key = en->second->instance_of->type.name.str();
    }
  }
  const std::string lookup_key(key);
  for (const auto& req : e.dyn_interface->requirements) {
    const auto met = program.conformance_methods.find(
        {e.dyn_interface, lookup_key, "", req.name});
    if (met != program.conformance_methods.end() && met->second.first &&
        met->second.first->generics.empty()) {
      on_fn(met->second.first);
    }
  }
}

}  // namespace reach_internal

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_REACH_WALK_H_
