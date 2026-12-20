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
#include "partition/reach_walk.h"
#include "partition/reachability.h"
#include "typed_walk.hpp"

namespace Agni {

using reach_internal::CollectConcreteNominalsImpl;
using reach_internal::ForEachDynConformanceMethod;
using typed_walk::walk_reach_stmt_impl;

bool TypeMentionsAnyParameter(const Type& t) {
  return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
         (t.form == Type::Array && t.length_expr != nullptr) ||
         (t.element && TypeMentionsAnyParameter(*t.element)) ||
         (t.error && TypeMentionsAnyParameter(*t.error)) ||
         (t.params && std::ranges::any_of(*t.params, [](const Type& p) {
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
  out.link_name = f.link_name;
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
  record_type(f.result);
  for (const auto& p : f.parameters) {
    record_type(p.type);
  }
  if (f.async_op) {
    record_type(f.async_op->type);
  }
  if (f.async_poll) {
    record_link(f.async_poll->link_name);
  }
  if (f.async_body) {
    record_link(f.async_body->link_name);
  }
  auto on_expr = [&](const Expr& e) {
    if (!e.link_name.Empty() && e.kind != Expr::Cast) {
      record_link(e.link_name);
    }
    if (e.kind == Expr::Cast &&
        (e.dyn_interface || e.type.interface_reference() ||
         e.type.owned_closure())) {
      for (const auto& slot : e.field_names) {
        record_link(slot);
      }
      ForEachDynConformanceMethod(
          program, e, [&](const Function* m) { record_link(m->link_name); });
    }
  };
  if (f.body) {
    walk_reach_stmt_impl(*f.body, on_expr, record_type);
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
  const auto entry = found->second.find(fn.link_name);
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
