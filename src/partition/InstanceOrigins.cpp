#include "partition/InstanceOrigins.hpp"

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
#include "partition/InstanceWalk.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"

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
    return u != 0 && u < program_.m_Units.size() &&
           program_.m_Units[u]->m_ShippedStd;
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
    instance_by_link_.emplace(result_.instances[i]->m_LinkName, i);
  }
  for (size_t u = 0; u < program_.m_Units.size(); ++u) {
    const auto& mod = program_.m_Units[u]->m_Module;
    if (IsStandardUnit(u)) {
      for (const auto& s : mod.m_Structures) {
        std_structs_.insert(&s);
      }
      for (const auto& en : mod.m_Enumerations) {
        std_enums_.insert(&en);
      }
      for (const auto& iface : mod.m_Interfaces) {
        std_ifaces_.insert(&iface);
        std_iface_names_.insert(iface.m_ModuleName.empty()
                                    ? iface.m_Name
                                    : iface.m_ModuleName + "." + iface.m_Name);
      }
    }
    for (const auto& c : mod.m_Constants) {
      const_units_.emplace(c.m_LinkName, u);
    }
    for (const auto& g : mod.m_Globals) {
      if (g.m_IsStatic) {
        static_units_.emplace(g.m_LinkName, u);
      }
      if (g.m_CExtern) {
        foreign_global_units_.emplace(
            g.m_LinkName.empty() ? g.m_Name : g.m_LinkName, u);
      }
    }
  }
}

bool OriginIndex::IsStandardType(const Type& t) {
  if (t.m_Form == Type::Form::Parameter) {
    return false;
  }
  if (t.m_Element && !IsStandardType(*t.m_Element)) {
    return false;
  }
  if (t.m_Error && !IsStandardType(*t.m_Error)) {
    return false;
  }
  if (t.m_Params) {
    for (const auto& p : *t.m_Params) {
      if (!IsStandardType(p)) {
        return false;
      }
    }
  }
  if (t.m_Args) {
    for (const auto& a : *t.m_Args) {
      if (!a.m_Value && !IsStandardType(a.m_Type)) {
        return false;
      }
    }
  }
  if (t.m_Form == Type::Form::Interface) {
    if (t.FnInterface()) {
      // `Fn` / `FnMut` / `FnOnce` — element and params were already checked
      // above.
      return true;
    }
    return std_iface_names_.contains(t.m_Name.Str());
  }
  if (t.m_Form != Type::Form::Named) {
    return true;
  }
  const std::string_view name = t.m_Name.Str();
  if (name == "void" || name == "bool" || name == "char" || name == "never" ||
      name == "f16" || name == "bf16" || name == "f32" || name == "f64" ||
      t.Bits() != 0 || t.Simd()) {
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
  if (program_.m_Structures) {
    if (const auto s_it = program_.m_Structures->find(t.m_Name.Str());
        s_it != program_.m_Structures->end()) {
      const Structure* s = s_it->second;
      ok = !s->m_Poisoned && !s->m_Placeholder;
      if (ok) {
        if (s->m_Tuple) {
          // Structural tuple: pure iff every field is pure.
        } else if (s->m_Closure != nullptr) {
          const auto u = instantiator_.MaybeUnitOf(s->m_Closure);
          ok = u && IsStandardUnit(*u);
        } else if (s->m_InstanceOf != nullptr) {
          ok = std_structs_.contains(s->m_InstanceOf);
          for (const auto& arg : s->m_InstanceArgs) {
            if (!ok) {
              break;
            }
            ok = IsStandardType(arg);
          }
        } else if (s->m_AsyncFn != nullptr) {
          ok = s->m_GenericUnit != nullptr && s->m_GenericUnit->m_ShippedStd &&
               !program_.m_Units.empty() &&
               s->m_GenericUnit != program_.m_Units[0].get();
        } else {
          ok = std_structs_.contains(s);
        }
      }
      if (ok && s->m_Destructor) {
        const auto u = instantiator_.MaybeUnitOf(s->m_Destructor);
        ok = u && IsStandardUnit(*u);
      }
      if (ok) {
        for (const auto& field : s->m_Fields) {
          if (!IsStandardType(field.m_Type)) {
            ok = false;
            break;
          }
        }
      }
      return ok;
    }
  }
  if (program_.m_Enumerations) {
    if (const auto e_it = program_.m_Enumerations->find(t.m_Name.Str());
        e_it != program_.m_Enumerations->end()) {
      const Enumeration* en = e_it->second;
      ok = !en->m_Poisoned && !en->m_Placeholder;
      if (ok) {
        if (en->m_InstanceOf != nullptr) {
          ok = std_enums_.contains(en->m_InstanceOf);
          for (const auto& arg : en->m_InstanceArgs) {
            if (!ok) {
              break;
            }
            ok = IsStandardType(arg);
          }
        } else if (en->m_ModuleName.empty()) {
          // Structural Result shape: pure iff every payload is pure.
        } else {
          ok = std_enums_.contains(en);
        }
      }
      if (ok && en->m_ReprType) {
        ok = IsStandardType(*en->m_ReprType);
      }
      if (ok && en->m_Destructor) {
        const auto u = instantiator_.MaybeUnitOf(en->m_Destructor);
        ok = u && IsStandardUnit(*u);
      }
      if (ok) {
        for (const auto& variant : en->m_Variants) {
          for (const auto& field : variant.m_Fields) {
            if (!IsStandardType(field.m_Type)) {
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

  return std_iface_names_.contains(t.m_Name.Str());
}

bool OriginIndex::IsStandardCall(const InstanceCall& call) {
  if (!call.m_Generic) {
    return true;
  }
  const auto u = instantiator_.MaybeUnitOf(call.m_Generic);
  if (!u || !IsStandardUnit(*u)) {
    return false;
  }
  for (const auto& arg : call.m_Args) {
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
  return IsStandardType(stmt.m_Type) &&
         (!stmt.m_Annotation || IsStandardType(*stmt.m_Annotation)) &&
         (!stmt.m_Destructure || IsStandardType(stmt.m_Destructure->m_Type));
}

bool OriginIndex::IsStandardNode(const Expr& e, std::vector<size_t>& edges) {
  if (!IsStandardType(e.m_Type)) {
    return false;
  }
  if ((e.m_Kind == Expr::Kind::Cast || e.m_Kind == Expr::Kind::PointerMethod) &&
      (e.m_CastType->m_Form != Type::Form::Named || !e.m_CastType->m_Name.Empty()) &&
      !IsStandardType(e.m_CastType)) {
    return false;
  }
  if (e.m_DynInterface && !std_ifaces_.contains(e.m_DynInterface)) {
    return false;
  }
  if (e.m_InstanceCall && !IsStandardCall(*e.m_InstanceCall)) {
    return false;
  }
  if (e.m_DynSlotCalls) {
    for (const auto& call : *e.m_DynSlotCalls) {
      if (call && !IsStandardCall(*call)) {
        return false;
      }
    }
  }
  // Interface casts carry a vtable name. Check the slot symbols instead.
  if (e.m_Kind == Expr::Kind::Cast &&
      (e.m_DynInterface != nullptr || e.m_LinkName.StartsWith("crux_vt$"))) {
    for (const auto& slot : e.m_FieldNames) {
      if (!IsStandardSymbol(slot, edges, SymbolKind::kVtableSlot)) {
        return false;
      }
    }
    return true;
  }
  // These pointer methods carry payload text in link_name.
  if (e.m_Kind == Expr::Kind::PointerMethod &&
      (e.m_Text == "assert" || e.m_Text.starts_with("atomic.") ||
       e.m_Text == "caller_location")) {
    return true;
  }
  return IsStandardSymbol(e.m_LinkName, edges, SymbolKind::kLink);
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
  if (!IsStandardType(f.m_Result)) {
    return false;
  }
  for (const auto& param : f.m_Parameters) {
    if (!IsStandardType(param.m_Type)) {
      return false;
    }
  }
  if (f.m_AsyncOp && !IsStandardType(f.m_AsyncOp->m_Type)) {
    return false;
  }
  bool ok = true;
  if (f.m_Body) {
    auto visit = [&](const auto& node) {
      ok = ok && IsStandardNode(node, edges);
    };
    WalkStmt(*f.m_Body, visit);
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
  for (size_t u = 1; u < program.m_Units.size(); ++u) {
    if (program.m_Units[u]->m_ShippedStd) {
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
