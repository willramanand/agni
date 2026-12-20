#include "partition/instance_origins.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "base/StringHash.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
#include "partition/partition.h"

namespace Agni {

namespace {
// A single placement borrows the program and instance graph while building
// indexes for symbols and memoizing nominal type queries.
class OriginIndex {
 public:
  OriginIndex(const Program& program, const Instantiator& instantiator,
              const Partition& result);
  bool IsStandardInstance(size_t i, std::vector<size_t>& edges);

 private:
  bool IsStandardUnit(size_t u) const {
    return u != 0 && u < program_.units.size() &&
           program_.units[u]->shipped_std;
  }
  bool IsStandardType(const Type& t);
  bool IsStandardNominal(const Type& t);
  bool IsStandardCall(const InstanceCall& call);
  bool IsStandardNode(const Stmt& stmt, std::vector<size_t>&);
  bool IsStandardNode(const Expr& e, std::vector<size_t>& edges);
  enum class SymbolKind { kLink, kVtableSlot };
  bool IsStandardSymbol(std::string_view name, std::vector<size_t>& edges,
                        SymbolKind kind) const;
  const Program& program_;
  const Instantiator& instantiator_;
  const Partition& result_;
  std::unordered_set<const Structure*> std_structs_;
  std::unordered_set<const Enumeration*> std_enums_;
  std::unordered_set<const Interface*> std_ifaces_;
  std::unordered_set<std::string, StringHash, std::equal_to<>> std_iface_names_;
  std::unordered_map<std::string_view, size_t> const_units_;
  std::unordered_map<std::string_view, size_t> static_units_;
  std::unordered_map<std::string_view, size_t> foreign_global_units_;
  std::unordered_map<std::string_view, size_t> instance_by_link_;

  enum class TypeOrigin : uint8_t { kVisiting, kUser, kStandard };
  std::unordered_map<std::string, TypeOrigin, StringHash, std::equal_to<>>
      type_memo_;
};

OriginIndex::OriginIndex(const Program& program,
                         const Instantiator& instantiator,
                         const Partition& result)
    : program_(program), instantiator_(instantiator), result_(result) {
  const size_t count = result_.instances.size();
  instance_by_link_.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    instance_by_link_.emplace(result_.instances[i]->link_name, i);
  }
  for (size_t u = 0; u < program_.units.size(); ++u) {
    const auto& mod = program_.units[u]->module;
    if (IsStandardUnit(u)) {
      for (const auto& s : mod.structures) {
        std_structs_.insert(&s);
      }
      for (const auto& en : mod.enumerations) {
        std_enums_.insert(&en);
      }
      for (const auto& iface : mod.interfaces) {
        std_ifaces_.insert(&iface);
        std_iface_names_.insert(iface.module_name.empty()
                                    ? iface.name
                                    : iface.module_name + "." + iface.name);
      }
    }
    for (const auto& c : mod.constants) {
      const_units_.emplace(c.link_name, u);
    }
    for (const auto& g : mod.globals) {
      if (g.is_static) {
        static_units_.emplace(g.link_name, u);
      }
      if (g.c_extern) {
        foreign_global_units_.emplace(
            g.link_name.empty() ? g.name : g.link_name, u);
      }
    }
  }
}

bool OriginIndex::IsStandardType(const Type& t) {
  if (t.form == Type::Parameter) {
    return false;
  }
  if (t.element && !IsStandardType(*t.element)) {
    return false;
  }
  if (t.error && !IsStandardType(*t.error)) {
    return false;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (!IsStandardType(p)) {
        return false;
      }
    }
  }
  if (t.args) {
    for (const auto& a : *t.args) {
      if (!a.value && !IsStandardType(a.type)) {
        return false;
      }
    }
  }
  if (t.form == Type::Interface) {
    if (t.fn_interface()) {
      // `Fn` / `FnMut` / `FnOnce` — element and params were already checked
      // above.
      return true;
    }
    return std_iface_names_.contains(t.name.str());
  }
  if (t.form != Type::Named) {
    return true;
  }
  const std::string_view name = t.name.str();
  if (name == "void" || name == "bool" || name == "char" || name == "never" ||
      name == "f16" || name == "bf16" || name == "f32" || name == "f64" ||
      t.bits() != 0 || t.simd()) {
    return true;
  }

  // A recursive query may rehash the map. References to entries stay valid.
  if (const auto it = type_memo_.find(name); it != type_memo_.end()) {
    return it->second != TypeOrigin::kUser;
  }
  TypeOrigin& state =
      type_memo_.emplace(std::string(name), TypeOrigin::kVisiting)
          .first->second;
  const bool ok = IsStandardNominal(t);
  state = ok ? TypeOrigin::kStandard : TypeOrigin::kUser;
  return ok;
}

bool OriginIndex::IsStandardNominal(const Type& t) {
  bool ok = false;
  if (program_.structures) {
    if (const auto s_it = program_.structures->find(t.name.str());
        s_it != program_.structures->end()) {
      const Structure* s = s_it->second;
      ok = !s->poisoned && !s->placeholder;
      if (ok) {
        if (s->tuple) {
          // Structural tuple: pure iff every field is pure.
        } else if (s->closure != nullptr) {
          const auto u = instantiator_.MaybeUnitOf(s->closure);
          ok = u && IsStandardUnit(*u);
        } else if (s->instance_of != nullptr) {
          ok = std_structs_.contains(s->instance_of);
          for (const auto& arg : s->instance_args) {
            if (!ok) {
              break;
            }
            ok = IsStandardType(arg);
          }
        } else if (s->async_fn != nullptr) {
          ok = s->generic_unit != nullptr && s->generic_unit->shipped_std &&
               !program_.units.empty() &&
               s->generic_unit != program_.units[0].get();
        } else {
          ok = std_structs_.contains(s);
        }
      }
      if (ok && s->destructor) {
        const auto u = instantiator_.MaybeUnitOf(s->destructor);
        ok = u && IsStandardUnit(*u);
      }
      if (ok) {
        for (const auto& field : s->fields) {
          if (!IsStandardType(field.type)) {
            ok = false;
            break;
          }
        }
      }
      return ok;
    }
  }
  if (program_.enumerations) {
    if (const auto e_it = program_.enumerations->find(t.name.str());
        e_it != program_.enumerations->end()) {
      const Enumeration* en = e_it->second;
      ok = !en->poisoned && !en->placeholder;
      if (ok) {
        if (en->instance_of != nullptr) {
          ok = std_enums_.contains(en->instance_of);
          for (const auto& arg : en->instance_args) {
            if (!ok) {
              break;
            }
            ok = IsStandardType(arg);
          }
        } else if (en->module_name.empty()) {
          // Structural Result shape: pure iff every payload is pure.
        } else {
          ok = std_enums_.contains(en);
        }
      }
      if (ok && en->repr_type) {
        ok = IsStandardType(*en->repr_type);
      }
      if (ok && en->destructor) {
        const auto u = instantiator_.MaybeUnitOf(en->destructor);
        ok = u && IsStandardUnit(*u);
      }
      if (ok) {
        for (const auto& variant : en->variants) {
          for (const auto& field : variant.fields) {
            if (!IsStandardType(field.type)) {
              ok = false;
              break;
            }
          }
          if (!ok) {
            break;
          }
        }
      }
      return ok;
    }
  }

  return std_iface_names_.contains(t.name.str());
}

bool OriginIndex::IsStandardCall(const InstanceCall& call) {
  if (!call.generic) {
    return true;
  }
  const auto u = instantiator_.MaybeUnitOf(call.generic);
  if (!u || !IsStandardUnit(*u)) {
    return false;
  }
  for (const auto& arg : call.args) {
    if (!IsStandardType(arg)) {
      return false;
    }
  }
  return true;
}

bool OriginIndex::IsStandardSymbol(std::string_view name,
                                   std::vector<size_t>& edges,
                                   SymbolKind kind) const {
  if (name.empty()) {
    return true;
  }
  if (const auto unit = instantiator_.MaybeUnitOfLink(name)) {
    return IsStandardUnit(*unit);
  }
  if (const auto it = instance_by_link_.find(name);
      it != instance_by_link_.end()) {
    edges.push_back(it->second);
    return true;
  }
  // A vtable slot must name a known function or instance.
  if (kind == SymbolKind::kVtableSlot) {
    return false;
  }
  for (const auto* symbols :
       {&const_units_, &static_units_, &foreign_global_units_}) {
    if (const auto it = symbols->find(name); it != symbols->end()) {
      return IsStandardUnit(it->second);
    }
  }
  return name.starts_with("crux_rt_") || name.starts_with("crux_math_") ||
         name.starts_with("crux_cpu_") || name.starts_with("crux_try_") ||
         name == "crux_panic" || name == "crux_allocate" ||
         name == "crux_deallocate" || name == "crux_note_drop";
}

bool OriginIndex::IsStandardNode(const Stmt& stmt, std::vector<size_t>&) {
  return IsStandardType(stmt.type) &&
         (!stmt.annotation || IsStandardType(*stmt.annotation)) &&
         (!stmt.destructure || IsStandardType(stmt.destructure->type));
}

bool OriginIndex::IsStandardNode(const Expr& e, std::vector<size_t>& edges) {
  if (!IsStandardType(e.type)) {
    return false;
  }
  if ((e.kind == Expr::Cast || e.kind == Expr::PointerMethod) &&
      (e.cast_type->form != Type::Named || !e.cast_type->name.empty()) &&
      !IsStandardType(e.cast_type)) {
    return false;
  }
  if (e.dyn_interface && !std_ifaces_.contains(e.dyn_interface)) {
    return false;
  }
  if (e.instance_call && !IsStandardCall(*e.instance_call)) {
    return false;
  }
  if (e.dyn_slot_calls) {
    for (const auto& call : *e.dyn_slot_calls) {
      if (call && !IsStandardCall(*call)) {
        return false;
      }
    }
  }
  // Interface casts carry a vtable name. Check the slot symbols instead.
  if (e.kind == Expr::Cast &&
      (e.dyn_interface != nullptr || e.link_name.StartsWith("crux_vt$"))) {
    for (const auto& slot : e.field_names) {
      if (!IsStandardSymbol(slot, edges, SymbolKind::kVtableSlot)) {
        return false;
      }
    }
    return true;
  }
  // These pointer methods carry payload text in link_name.
  if (e.kind == Expr::PointerMethod &&
      (e.text == "assert" || e.text.starts_with("atomic.") ||
       e.text == "caller_location")) {
    return true;
  }
  return IsStandardSymbol(e.link_name, edges, SymbolKind::kLink);
}

bool OriginIndex::IsStandardInstance(size_t i, std::vector<size_t>& edges) {
  if (!IsStandardUnit(result_.instance_units[i]) ||
      i >= instantiator_.templates_.size() || !instantiator_.templates_[i]) {
    return false;
  }

  for (const size_t unit : instantiator_.callee_units_[i]) {
    if (!IsStandardUnit(unit)) {
      return false;
    }
  }
  if (i < instantiator_.args_of_.size()) {
    for (const auto& arg : instantiator_.args_of_[i]) {
      if (!IsStandardType(arg)) {
        return false;
      }
    }
  }
  const Function& f = *result_.instances[i];
  if (!IsStandardType(f.result)) {
    return false;
  }
  for (const auto& param : f.parameters) {
    if (!IsStandardType(param.type)) {
      return false;
    }
  }
  if (f.async_op && !IsStandardType(f.async_op->type)) {
    return false;
  }
  bool ok = true;
  if (f.body) {
    auto visit = [&](const auto& node) {
      ok = ok && IsStandardNode(node, edges);
    };
    WalkStmt(*f.body, visit);
  }
  return ok;
}
}  // namespace

std::vector<bool> ClassifyStandardInstances(const Program& program,
                                            const Instantiator& instantiator,
                                            const Partition& result) {
  const size_t count = result.instances.size();
  std::vector<bool> pure(count, false);
  if (count == 0) {
    return pure;
  }
  bool any_std_unit = false;
  for (size_t u = 1; u < program.units.size(); ++u) {
    if (program.units[u]->shipped_std) {
      any_std_unit = true;
      break;
    }
  }
  if (!any_std_unit) {
    return pure;
  }

  OriginIndex index(program, instantiator, result);
  std::vector<std::vector<size_t>> extra_edges(count);
  for (size_t i = 0; i < count; ++i) {
    pure[i] = index.IsStandardInstance(i, extra_edges[i]);
  }

  // Propagate non-std taint transitively across instance call edges until fixed
  // point.
  for (bool changed = true; changed;) {
    changed = false;
    for (size_t i = 0; i < count; ++i) {
      if (!pure[i]) {
        continue;
      }
      for (const size_t callee : instantiator.callees_[i]) {
        if (callee >= count || !pure[callee]) {
          pure[i] = false;
          changed = true;
          break;
        }
      }
      if (!pure[i]) {
        continue;
      }
      for (const size_t callee : extra_edges[i]) {
        if (callee >= count || !pure[callee]) {
          pure[i] = false;
          changed = true;
          break;
        }
      }
    }
  }
  return pure;
}

}  // namespace Agni
