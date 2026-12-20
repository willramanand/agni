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

#include "base/string_hash.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "partition/instance_walk.h"
#include "partition/instantiator.h"
#include "partition/partition.h"

namespace crux {

// Phase 7B: identifies generic instances that depend 100% strictly on
// `shipped_std` units and built-in primitives (zero user types, functions,
// constants, statics, closures, or interfaces). Pure-std instances are
// partitioned into canonical `<std-instances>` CGUs eligible for cross-project
// `AGNI_STD_CACHE` sharing and immune to user-code edits.
std::vector<bool> ClassifyStandardInstances(const Program& program,
                                            const Instantiator& instantiator,
                                            const Partition& result) {
  const size_t count = result.instances.size();
  std::vector<bool> pure(count, false);
  if (count == 0) {
    return pure;
  }
  auto is_std_unit = [&](size_t u) -> bool {
    return u != 0 && u < program.units.size() && program.units[u]->shipped_std;
  };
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

  std::unordered_set<const Structure*> std_structs;
  std::unordered_set<const Enumeration*> std_enums;
  std::unordered_set<const Interface*> std_ifaces;
  std::unordered_set<std::string, StringHash, std::equal_to<>> std_iface_names;
  std::unordered_map<std::string_view, size_t> const_units;
  std::unordered_map<std::string_view, size_t> static_units;
  std::unordered_map<std::string_view, size_t> foreign_global_units;
  std::unordered_map<std::string_view, size_t> instance_by_link;
  instance_by_link.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    instance_by_link.emplace(result.instances[i]->link_name, i);
  }
  for (size_t u = 0; u < program.units.size(); ++u) {
    const auto& mod = program.units[u]->module;
    if (is_std_unit(u)) {
      for (const auto& s : mod.structures) {
        std_structs.insert(&s);
      }
      for (const auto& en : mod.enumerations) {
        std_enums.insert(&en);
      }
      for (const auto& iface : mod.interfaces) {
        std_ifaces.insert(&iface);
        std_iface_names.insert(iface.module_name.empty()
                                   ? iface.name
                                   : iface.module_name + "." + iface.name);
      }
    }
    for (const auto& c : mod.constants) {
      const_units.emplace(c.link_name, u);
    }
    for (const auto& g : mod.globals) {
      if (g.is_static) {
        static_units.emplace(g.link_name, u);
      }
      if (g.c_extern) {
        foreign_global_units.emplace(g.link_name.empty() ? g.name : g.link_name,
                                     u);
      }
    }
  }

  // 0 = in-progress (cycle guard), 1 = non-std, 2 = pure-std
  std::unordered_map<std::string, uint8_t, StringHash, std::equal_to<>>
      type_memo;
  auto is_pure_type = [&](const auto& self, const Type& t) -> bool {
    if (t.form == Type::Parameter) {
      return false;
    }
    if (t.element && !self(self, *t.element)) {
      return false;
    }
    if (t.error && !self(self, *t.error)) {
      return false;
    }
    if (t.params) {
      for (const auto& p : *t.params) {
        if (!self(self, p)) {
          return false;
        }
      }
    }
    if (t.args) {
      for (const auto& a : *t.args) {
        if (!a.value && !self(self, a.type)) {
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
      return std_iface_names.contains(t.name.str());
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
    if (const auto it = type_memo.find(name); it != type_memo.end()) {
      return it->second != 1;
    }
    // Hold a reference to the mapped value (stable across unordered_map
    // rehashes during recursive `self(...)` calls; iterators are NOT).
    uint8_t& state =
        type_memo.emplace(std::string(name), uint8_t{0}).first->second;
    bool ok = false;
    if (program.structures) {
      if (const auto s_it = program.structures->find(t.name.str());
          s_it != program.structures->end()) {
        const Structure* s = s_it->second;
        ok = !s->poisoned && !s->placeholder;
        if (ok) {
          if (s->tuple) {
            // Structural tuple: pure iff every field is pure.
          } else if (s->closure != nullptr) {
            const auto u = instantiator.MaybeUnitOf(s->closure);
            ok = u && is_std_unit(*u);
          } else if (s->instance_of != nullptr) {
            ok = std_structs.contains(s->instance_of);
            for (const auto& arg : s->instance_args) {
              if (!ok) {
                break;
              }
              ok = self(self, arg);
            }
          } else if (s->async_fn != nullptr) {
            ok = s->generic_unit != nullptr && s->generic_unit->shipped_std &&
                 !program.units.empty() &&
                 s->generic_unit != program.units[0].get();
          } else {
            ok = std_structs.contains(s);
          }
        }
        if (ok && s->destructor) {
          const auto u = instantiator.MaybeUnitOf(s->destructor);
          ok = u && is_std_unit(*u);
        }
        if (ok) {
          for (const auto& field : s->fields) {
            if (!self(self, field.type)) {
              ok = false;
              break;
            }
          }
        }
        state = ok ? 2 : 1;
        return ok;
      }
    }
    if (program.enumerations) {
      if (const auto e_it = program.enumerations->find(t.name.str());
          e_it != program.enumerations->end()) {
        const Enumeration* en = e_it->second;
        ok = !en->poisoned && !en->placeholder;
        if (ok) {
          if (en->instance_of != nullptr) {
            ok = std_enums.contains(en->instance_of);
            for (const auto& arg : en->instance_args) {
              if (!ok) {
                break;
              }
              ok = self(self, arg);
            }
          } else if (en->module_name.empty()) {
            // Structural Result shape: pure iff every payload is pure.
          } else {
            ok = std_enums.contains(en);
          }
        }
        if (ok && en->repr_type) {
          ok = self(self, *en->repr_type);
        }
        if (ok && en->destructor) {
          const auto u = instantiator.MaybeUnitOf(en->destructor);
          ok = u && is_std_unit(*u);
        }
        if (ok) {
          for (const auto& variant : en->variants) {
            for (const auto& field : variant.fields) {
              if (!self(self, field.type)) {
                ok = false;
                break;
              }
            }
            if (!ok) {
              break;
            }
          }
        }
        state = ok ? 2 : 1;
        return ok;
      }
    }
    if (std_iface_names.contains(name)) {
      state = 2;
      return true;
    }
    state = 1;
    return false;
  };

  std::vector<std::vector<size_t>> extra_edges(count);
  for (size_t i = 0; i < count; ++i) {
    if (!is_std_unit(result.instance_units[i]) ||
        i >= instantiator.templates_.size() || !instantiator.templates_[i]) {
      continue;
    }
    bool ok = true;
    for (const size_t cu : instantiator.callee_units_[i]) {
      if (!is_std_unit(cu)) {
        ok = false;
        break;
      }
    }
    if (ok && i < instantiator.args_of_.size()) {
      for (const auto& arg : instantiator.args_of_[i]) {
        if (!is_pure_type(is_pure_type, arg)) {
          ok = false;
          break;
        }
      }
    }
    const Function& f = *result.instances[i];
    if (ok && !is_pure_type(is_pure_type, f.result)) {
      ok = false;
    }
    if (ok) {
      for (const auto& p : f.parameters) {
        if (!is_pure_type(is_pure_type, p.type)) {
          ok = false;
          break;
        }
      }
    }
    if (ok && f.async_op && !is_pure_type(is_pure_type, f.async_op->type)) {
      ok = false;
    }
    if (ok && f.body) {
      struct BodyCheck {
        bool& ok;
        const decltype(is_pure_type)& check_type;
        const decltype(is_std_unit)& check_unit;
        const Instantiator& inst;
        const std::unordered_set<const Interface*>& std_ifaces;
        const std::unordered_map<std::string_view, size_t>& const_units;
        const std::unordered_map<std::string_view, size_t>& static_units;
        const std::unordered_map<std::string_view, size_t>&
            foreign_global_units;
        const std::unordered_map<std::string_view, size_t>& instance_by_link;
        std::vector<size_t>& edges;

        void operator()(const Stmt& st) const {
          if (!ok) {
            return;
          }
          if (!check_type(check_type, st.type)) {
            ok = false;
            return;
          }
          if (st.annotation && !check_type(check_type, *st.annotation)) {
            ok = false;
            return;
          }
          if (st.destructure && !check_type(check_type, st.destructure->type)) {
            ok = false;
            return;
          }
        }
        void operator()(const Expr& e) const {
          if (!ok) {
            return;
          }
          if (!check_type(check_type, e.type)) {
            ok = false;
            return;
          }
          if ((e.kind == Expr::Cast || e.kind == Expr::PointerMethod) &&
              (e.cast_type->form != Type::Named ||
               !e.cast_type->name.empty()) &&
              !check_type(check_type, e.cast_type)) {
            ok = false;
            return;
          }
          if (e.dyn_interface && !std_ifaces.contains(e.dyn_interface)) {
            ok = false;
            return;
          }
          if (e.instance_call && e.instance_call->generic) {
            const auto u = inst.MaybeUnitOf(e.instance_call->generic);
            if (!u || !check_unit(*u)) {
              ok = false;
              return;
            }
            for (const auto& arg : e.instance_call->args) {
              if (!check_type(check_type, arg)) {
                ok = false;
                return;
              }
            }
          }
          if (e.dyn_slot_calls) {
            for (const auto& call : *e.dyn_slot_calls) {
              if (!call || !call->generic) {
                continue;
              }
              const auto u = inst.MaybeUnitOf(call->generic);
              if (!u || !check_unit(*u)) {
                ok = false;
                return;
              }
              for (const auto& arg : call->args) {
                if (!check_type(check_type, arg)) {
                  ok = false;
                  return;
                }
              }
            }
          }
          // On `Expr::PointerMethod`, `link_name` carries payload text (assert
          // message, atomic orderings, caller fn display name) rather than a
          // symbol, except for reflection/annotation queries. On interface
          // coercion (`Expr::Cast` with `dyn_interface` or `crux_vt$` prefix),
          // `link_name` is the vtable symbol whose concrete type, interface,
          // and slot calls are checked above; we also verify every non-empty
          // vtable slot symbol in `e.field_names`.
          const bool is_vtable_cast =
              e.kind == Expr::Cast && (e.dyn_interface != nullptr ||
                                       e.link_name.starts_with("crux_vt$"));
          if (is_vtable_cast) {
            for (const auto& slot : e.field_names) {
              if (slot.empty()) {
                continue;
              }
              if (const auto u = inst.MaybeUnitOfLink(slot)) {
                if (!check_unit(*u)) {
                  ok = false;
                  return;
                }
              } else if (const auto it = instance_by_link.find(slot);
                         it != instance_by_link.end()) {
                edges.push_back(it->second);
              } else {
                ok = false;
                return;
              }
            }
          }
          const bool skip_link_name =
              is_vtable_cast ||
              (e.kind == Expr::PointerMethod &&
               (e.text == "assert" || e.text.starts_with("atomic.") ||
                e.text == "caller_location"));
          if (!skip_link_name && !e.link_name.empty()) {
            if (const auto u = inst.MaybeUnitOfLink(e.link_name)) {
              if (!check_unit(*u)) {
                ok = false;
                return;
              }
            } else if (const auto it = instance_by_link.find(e.link_name);
                       it != instance_by_link.end()) {
              edges.push_back(it->second);
            } else if (const auto c_it = const_units.find(e.link_name);
                       c_it != const_units.end()) {
              if (!check_unit(c_it->second)) {
                ok = false;
                return;
              }
            } else if (const auto s_it = static_units.find(e.link_name);
                       s_it != static_units.end()) {
              if (!check_unit(s_it->second)) {
                ok = false;
                return;
              }
            } else if (const auto f_it = foreign_global_units.find(e.link_name);
                       f_it != foreign_global_units.end()) {
              if (!check_unit(f_it->second)) {
                ok = false;
                return;
              }
            } else if (!e.link_name.starts_with("crux_rt_") &&
                       !e.link_name.starts_with("crux_math_") &&
                       !e.link_name.starts_with("crux_cpu_") &&
                       !e.link_name.starts_with("crux_try_") &&
                       e.link_name != "crux_panic" &&
                       e.link_name != "crux_allocate" &&
                       e.link_name != "crux_deallocate" &&
                       e.link_name != "crux_note_drop") {
              // Unrecognized external symbol: fail closed.
              ok = false;
              return;
            }
          }
        }
      } checker{ok,
                is_pure_type,
                is_std_unit,
                instantiator,
                std_ifaces,
                const_units,
                static_units,
                foreign_global_units,
                instance_by_link,
                extra_edges[i]};
      WalkStmt(*f.body, checker);
    }
    pure[i] = ok;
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

}  // namespace crux
