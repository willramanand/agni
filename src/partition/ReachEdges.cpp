#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <set>
#include <span>
#include <string>
#include <string_view>

#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "partition/ReachWalk.hpp"
#include "partition/Reachability.hpp"
#include "typed_walk.hpp"

namespace Agni {

using reach_internal::CollectConcreteNominalsImpl;
using reach_internal::ForEachDynConformanceMethod;
using typed_walk::walk_reach_stmt_impl;

bool TypeMentionsAnyParameter(const Type& t) {
  return t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric) ||
         (t.m_Form == Type::Form::Array && t.m_LengthExpr != nullptr) ||
         (t.m_Element && TypeMentionsAnyParameter(*t.m_Element)) ||
         (t.m_Error && TypeMentionsAnyParameter(*t.m_Error)) ||
         (t.m_Params && std::ranges::any_of(*t.m_Params, [](const Type& p) {
            return TypeMentionsAnyParameter(p);
          }));
}

void CollectConcreteNominals(
    const Type& t, const std::function<void(std::string_view)>& on_name) {
  CollectConcreteNominalsImpl(t, on_name);
}

void WalkReachStmt(const Stmt& s,
                   const std::function<void(const Expr&)>& on_expr,
                   const std::function<void(const Type&)>& on_type) {
  walk_reach_stmt_impl(s, on_expr, on_type);
}

SummaryFunctionReach ExtractFunctionReach(const Program& program,
                                          const Function& f) {
  SummaryFunctionReach out;
  out.link_name = f.m_LinkName;
  std::set<std::string> callees;
  std::set<std::string, std::less<>> nominals;
  auto record_type = [&](const Type& root_type) {
    CollectConcreteNominalsImpl(root_type, [&](std::string_view name) {
      if (!nominals.contains(name)) {
        nominals.emplace(name);
      }
    });
  };
  auto record_link = [&](std::string_view link) {
    if (!link.empty()) {
      callees.emplace(link);
    }
  };
  record_type(f.m_Result);
  for (const auto& p : f.m_Parameters) {
    record_type(p.m_Type);
  }
  if (f.m_AsyncOp) {
    record_type(f.m_AsyncOp->m_Type);
  }
  if (f.m_AsyncPoll) {
    record_link(f.m_AsyncPoll->m_LinkName);
  }
  if (f.m_AsyncBody) {
    record_link(f.m_AsyncBody->m_LinkName);
  }
  auto on_expr = [&](const Expr& e) {
    if (!e.m_LinkName.Empty() && e.m_Kind != Expr::Kind::Cast) {
      record_link(e.m_LinkName);
    }
    if (e.m_Kind == Expr::Kind::Cast &&
        (e.m_DynInterface || e.m_Type.InterfaceReference() ||
         e.m_Type.OwnedClosure())) {
      for (const auto& slot : e.m_FieldNames) {
        record_link(slot);
      }
      ForEachDynConformanceMethod(
          program, e, [&](const Function* m) { record_link(m->m_LinkName); });
    }
  };
  if (f.m_Body) {
    walk_reach_stmt_impl(*f.m_Body, on_expr, record_type);
  }
  out.callees.assign(callees.begin(), callees.end());
  out.nominal_types.assign(nominals.begin(), nominals.end());
  return out;
}

const SummaryFunctionReach* ReachabilityReplay::Outgoing(
    size_t unit, const Function& fn) const {
  if (!edges || unit >= predictions.size()) {
    return nullptr;
  }
  const auto& digest = predictions[unit];
  const std::string key(reinterpret_cast<const char*>(digest.data()),
                        digest.size());
  const auto found = edges->units.find(key);
  if (found == edges->units.end()) {
    return nullptr;
  }
  const auto entry = found->second.find(fn.m_LinkName);
  return entry == found->second.end() ? nullptr : &entry->second;
}

std::span<const ReachabilityReplay::Call> ReachabilityReplay::FunctionCalls(
    const Function& fn) const {
  if (by_function) {
    if (const auto found = by_function->find(&fn);
        found != by_function->end()) {
      return found->second;
    }
  }
  return {};
}

}  // namespace Agni
