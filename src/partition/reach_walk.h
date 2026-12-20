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
  if (t.m_Form == Type::Form::Named && !t.m_Element && !t.m_Error && !t.m_Params) {
    const std::string_view sv = t.m_Name.Str();
    if (sv.empty() ||
        (sv[0] != '(' && sv.find('.') == std::string_view::npos)) {
      return false;
    }
    if (!(t.m_Traits && t.m_Traits->m_Parametric)) {
      on_name(sv);
      return false;
    }
    return true;
  }
  bool parametric = t.m_Form == Type::Form::Parameter ||
                    (t.m_Traits && t.m_Traits->m_Parametric) ||
                    (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr);
  if (t.m_Element && CollectConcreteNominalsImpl(*t.m_Element, on_name)) {
    parametric = true;
  }
  if (t.m_Error && CollectConcreteNominalsImpl(*t.m_Error, on_name)) {
    parametric = true;
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
      if (CollectConcreteNominalsImpl(p, on_name)) {
        parametric = true;
      }
    }
  }
  if (!parametric && t.m_Form == Type::Form::Named && !t.m_Name.Empty() &&
      t.m_Name != "void") {
    on_name(std::string_view(t.m_Name.Str()));
  }
  return parametric;
}

template <class OnFn>
void ForEachDynConformanceMethod(const Program& program, const Expr& e,
                                 OnFn&& on_fn) {
  if (e.m_Kind != Expr::Kind::Cast || !e.m_DynInterface || e.m_Args.empty() ||
      !e.m_Args[0] || !e.m_Args[0]->m_Type.m_Element) {
    return;
  }
  const Type& concrete = *e.m_Args[0]->m_Type.m_Element;
  if (concrete.m_Form != Type::Form::Named || TypeMentionsAnyParameter(concrete)) {
    return;
  }
  std::string_view key = concrete.m_Name.Str();
  if (program.m_Structures) {
    if (const auto s = program.m_Structures->find(concrete.m_Name);
        s != program.m_Structures->end() && s->second->m_InstanceOf) {
      key = s->second->m_InstanceOf->m_Type.m_Name.Str();
    }
  }
  if (program.m_Enumerations) {
    if (const auto en = program.m_Enumerations->find(concrete.m_Name);
        en != program.m_Enumerations->end() && en->second->m_InstanceOf) {
      key = en->second->m_InstanceOf->m_Type.m_Name.Str();
    }
  }
  const std::string lookup_key(key);
  for (const auto& req : e.m_DynInterface->m_Requirements) {
    const auto met = program.m_ConformanceMethods.find(
        {e.m_DynInterface, lookup_key, "", req.m_Name});
    if (met != program.m_ConformanceMethods.end() && met->second.first &&
        met->second.first->m_Generics.empty()) {
      on_fn(met->second.first);
    }
  }
}

}  // namespace reach_internal

}  // namespace Agni

#endif  // AGNI_SRC_PARTITION_REACH_WALK_H_
