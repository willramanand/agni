#include "borrow/PinningInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"

namespace Agni::pinning::detail {

bool has_task_fixed_ann(const std::vector<BuiltinAnnotation>& annotations) {
  for (const auto& a : annotations) {
    if (a.space == "task" && a.name == "fixed") {
      return true;
    }
  }
  return false;
}

bool is_fixed_step(const Program& program,
                   const std::unordered_set<const Structure*>& fixed_structs,
                   const std::unordered_set<const Enumeration*>& fixed_enums,
                   const Type& t, size_t depth) {
  if (depth > 128) {
    return false;
  }
  if (t.traits && t.traits->fixed) {
    return true;
  }
  switch (t.form) {
    case Type::Named: {
      if (program.structures) {
        if (const auto it = program.structures->find(t.name.str());
            it != program.structures->end() && it->second) {
          return fixed_structs.contains(it->second);
        }
      }
      if (program.enumerations) {
        if (const auto it = program.enumerations->find(t.name.str());
            it != program.enumerations->end() && it->second) {
          return fixed_enums.contains(it->second);
        }
      }
      return false;
    }
    case Type::Optional:
      return t.element && is_fixed_step(program, fixed_structs, fixed_enums,
                                        *t.element, depth + 1);
    case Type::Array:
      if (t.length == Type::unsized || !t.element) {
        return false;
      }
      return is_fixed_step(program, fixed_structs, fixed_enums, *t.element,
                           depth + 1);
    case Type::Result:
      return (t.element && is_fixed_step(program, fixed_structs, fixed_enums,
                                         *t.element, depth + 1)) ||
             (t.error && is_fixed_step(program, fixed_structs, fixed_enums,
                                       *t.error, depth + 1));
    case Type::Tuple:
      if (!t.params) {
        return false;
      }
      return std::ranges::any_of(*t.params, [&](const Type& elem) {
        return is_fixed_step(program, fixed_structs, fixed_enums, elem,
                             depth + 1);
      });
    // Cut points: indirection, views, raw pointers, opaque generic params,
    // function pointers.
    case Type::Owner:
    case Type::SharedReference:
    case Type::MutableReference:
    case Type::Pointer:
    case Type::ConstPointer:
    case Type::Interface:
    case Type::FnPointer:
    case Type::Parameter:
      return false;
  }
  return false;
}

const GenericParam* find_generic_param(const Program& program,
                                       const Function* fn,
                                       std::string_view name) {
  if (!fn) {
    return nullptr;
  }
  for (const auto& g : fn->generics) {
    if (g.name == name) {
      return &g;
    }
  }
  const auto dot = fn->name.find('.');
  if (dot != std::string::npos) {
    if (fn->receiver && !fn->parameters.empty()) {
      const Type* recv = fn->parameters[0].type.element
                             ? fn->parameters[0].type.element.get()
                             : &fn->parameters[0].type;
      if (recv && recv->form == Type::Named) {
        const std::string key = recv->name.str();
        if (program.structures) {
          if (const auto it = program.structures->find(key);
              it != program.structures->end() && it->second) {
            for (const auto& g : it->second->generics) {
              if (g.name == name) {
                return &g;
              }
            }
          }
        }
        if (program.enumerations) {
          if (const auto it = program.enumerations->find(key);
              it != program.enumerations->end() && it->second) {
            for (const auto& g : it->second->generics) {
              if (g.name == name) {
                return &g;
              }
            }
          }
        }
      }
    }
    const std::string short_owner = fn->name.substr(0, dot);
    for (const auto& u : program.units) {
      if (!u) {
        continue;
      }
      const bool owns_fn = std::ranges::any_of(
          u->module.functions,
          [&](const Function& cand) { return &cand == fn; });
      if (!owns_fn) {
        continue;
      }
      for (const auto& st : u->module.structures) {
        if (st.name == short_owner) {
          for (const auto& g : st.generics) {
            if (g.name == name) {
              return &g;
            }
          }
        }
      }
      for (const auto& en : u->module.enumerations) {
        if (en.name == short_owner) {
          for (const auto& g : en.generics) {
            if (g.name == name) {
              return &g;
            }
          }
        }
      }
    }
  }
  return nullptr;
}

bool contains_maybe_fixed_param(
    const Program& program, const FixedIndex& index, const Type& t,
    const Function* current_fn, const std::vector<GenericParam>* decl_generics,
    const std::unordered_map<std::string, Type>* subst,
    std::unordered_set<const void*>& visiting, size_t depth,
    bool operation_only) {
  if (depth > 128) {
    return false;
  }
  switch (t.form) {
    case Type::Parameter: {
      const std::string pname = t.name.str();
      if (pname.ends_with(".Output")) {
        // Associated Operation.Output values are returned/moved out of
        // Poll::ready by value (e.g. Join/Join3/Select out_a replacement) and
        // never pinned inside the combinator.
        return false;
      }
      if (subst) {
        if (const auto sit = subst->find(pname); sit != subst->end()) {
          return is_fixed_type(program, index, sit->second) ||
                 contains_maybe_fixed_param(
                     program, index, sit->second, current_fn, nullptr, nullptr,
                     visiting, depth + 1, operation_only);
        }
      }
      const GenericParam* param = nullptr;
      if (decl_generics) {
        for (const auto& g : *decl_generics) {
          if (g.name == pname) {
            param = &g;
            break;
          }
        }
      }
      if (!param && !decl_generics) {
        param = find_generic_param(program, current_fn, pname);
      }
      if (param && (param->copy_bound || param->plain_bound)) {
        return false;  // P5: Copy/Plain bound rules out any Fixed instantiation
      }
      if (operation_only) {
        const Interface* op_iface = program.lang_interface(LangItem::Operation);
        bool has_op = false;
        if (param && op_iface) {
          for (const auto& [u_ptr, iface] : param->interfaces) {
            (void)u_ptr;
            if (iface == op_iface) {
              has_op = true;
              break;
            }
          }
        }
        return has_op;
      }
      return true;
    }
    case Type::Named: {
      if (program.structures) {
        if (const auto it = program.structures->find(t.name.str());
            it != program.structures->end() && it->second) {
          const Structure* st = it->second;
          if (st->c_opaque || !visiting.insert(st).second) {
            return false;
          }
          std::unordered_map<std::string, Type> child_subst;
          const std::unordered_map<std::string, Type>* next_subst = nullptr;
          const std::vector<GenericParam>* next_decl_generics = nullptr;
          if (t.args && !t.args->empty() && !st->generics.empty() &&
              t.args->size() == st->generics.size()) {
            for (size_t i = 0; i < st->generics.size(); ++i) {
              child_subst.emplace(st->generics[i].name, (*t.args)[i].type);
            }
            next_subst = &child_subst;
            next_decl_generics = &st->generics;
          } else if (!st->instance_of && !st->generics.empty()) {
            next_decl_generics = &st->generics;
          }
          const bool hit = std::ranges::any_of(st->fields, [&](const Field& f) {
            return contains_maybe_fixed_param(
                program, index, f.type, current_fn, next_decl_generics,
                next_subst, visiting, depth + 1, operation_only);
          });
          visiting.erase(st);
          return hit;
        }
      }
      if (program.enumerations) {
        if (const auto it = program.enumerations->find(t.name.str());
            it != program.enumerations->end() && it->second) {
          const Enumeration* en = it->second;
          if (!visiting.insert(en).second) {
            return false;
          }
          std::unordered_map<std::string, Type> child_subst;
          const std::unordered_map<std::string, Type>* next_subst = nullptr;
          const std::vector<GenericParam>* next_decl_generics = nullptr;
          if (t.args && !t.args->empty() && !en->generics.empty() &&
              t.args->size() == en->generics.size()) {
            for (size_t i = 0; i < en->generics.size(); ++i) {
              child_subst.emplace(en->generics[i].name, (*t.args)[i].type);
            }
            next_subst = &child_subst;
            next_decl_generics = &en->generics;
          } else if (!en->instance_of && !en->generics.empty()) {
            next_decl_generics = &en->generics;
          }
          bool hit = false;
          for (const auto& v : en->variants) {
            if (v.inactive) {
              continue;
            }
            if (std::ranges::any_of(v.fields, [&](const Field& f) {
                  return contains_maybe_fixed_param(
                      program, index, f.type, current_fn, next_decl_generics,
                      next_subst, visiting, depth + 1, operation_only);
                })) {
              hit = true;
              break;
            }
          }
          visiting.erase(en);
          return hit;
        }
      }
      return false;
    }
    case Type::Optional:
      return t.element &&
             contains_maybe_fixed_param(program, index, *t.element, current_fn,
                                        decl_generics, subst, visiting,
                                        depth + 1, operation_only);
    case Type::Array:
      if (t.length == Type::unsized || !t.element) {
        return false;
      }
      return contains_maybe_fixed_param(program, index, *t.element, current_fn,
                                        decl_generics, subst, visiting,
                                        depth + 1, operation_only);
    case Type::Result:
      return (t.element &&
              contains_maybe_fixed_param(program, index, *t.element, current_fn,
                                         decl_generics, subst, visiting,
                                         depth + 1, operation_only)) ||
             (t.error &&
              contains_maybe_fixed_param(program, index, *t.error, current_fn,
                                         decl_generics, subst, visiting,
                                         depth + 1, operation_only));
    case Type::Tuple:
      if (!t.params) {
        return false;
      }
      return std::ranges::any_of(*t.params, [&](const Type& elem) {
        return contains_maybe_fixed_param(program, index, elem, current_fn,
                                          decl_generics, subst, visiting,
                                          depth + 1, operation_only);
      });
    case Type::Owner:
    case Type::SharedReference:
    case Type::MutableReference:
    case Type::Pointer:
    case Type::ConstPointer:
    case Type::Interface:
    case Type::FnPointer:
      return false;
  }
  return false;
}

bool is_pin_kind_unsafe_for_move(PinKind kind) {
  return kind != PinKind::NonFixed;
}


bool places_overlap(const TrackedPlace& a, const TrackedPlace& b) {
  if (a.symbol < 0 || a.symbol != b.symbol) {
    return false;
  }
  const size_t n = std::min(a.steps.size(), b.steps.size());
  for (size_t i = 0; i < n; ++i) {
    if (a.steps[i] != b.steps[i]) {
      return false;
    }
  }
  // An `own` heap dereference (`*b`) does not relocate when its owning stack
  // handle (`b`) moves.
  for (size_t i = n; i < a.steps.size(); ++i) {
    if (a.steps[i].kind == PlaceStep::Kind::DerefOwn) {
      return false;
    }
  }
  for (size_t i = n; i < b.steps.size(); ++i) {
    if (b.steps[i].kind == PlaceStep::Kind::DerefOwn) {
      return false;
    }
  }
  return true;
}

bool place_within_or_equal(const TrackedPlace& parent,
                           const TrackedPlace& candidate) {
  if (parent.symbol < 0 || parent.symbol != candidate.symbol ||
      candidate.steps.size() < parent.steps.size()) {
    return false;
  }
  for (size_t i = 0; i < parent.steps.size(); ++i) {
    if (parent.steps[i] != candidate.steps[i]) {
      return false;
    }
  }
  return true;
}


bool FlowState::origin_less(const TrackedPlace& a, const TrackedPlace& b) {
  if (a.symbol != b.symbol) {
    return a.symbol < b.symbol;
  }
  if (a.steps.size() != b.steps.size()) {
    return a.steps.size() < b.steps.size();
  }
  for (size_t i = 0; i < a.steps.size(); ++i) {
    if (a.steps[i].kind != b.steps[i].kind) {
      return static_cast<int>(a.steps[i].kind) <
             static_cast<int>(b.steps[i].kind);
    }
    if (a.steps[i].name != b.steps[i].name) {
      return a.steps[i].name < b.steps[i].name;
    }
  }
  return false;
}

bool FlowState::origin_list_eq(const std::vector<TrackedPlace>& a,
                           const std::vector<TrackedPlace>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (size_t i = 0; i < a.size(); ++i) {
    if (a[i].symbol != b[i].symbol || a[i].steps != b[i].steps) {
      return false;
    }
  }
  return true;
}

void FlowState::merge_origins(std::vector<TrackedPlace>& dst,
                          const std::vector<TrackedPlace>& src) {
  for (const auto& p : src) {
    const bool dup = std::ranges::any_of(dst, [&](const TrackedPlace& ex) {
      return ex.symbol == p.symbol && ex.steps == p.steps;
    });
    if (!dup) {
      dst.push_back(p);
    }
  }
  std::sort(dst.begin(), dst.end(), origin_less);
}

void FlowState::set_origins(int sym, const std::vector<TrackedPlace>& origins) {
  if (origins.empty()) {
    ref_origins.erase(sym);
    return;
  }
  std::vector<TrackedPlace> deduped;
  merge_origins(deduped, origins);
  ref_origins.insert_or_assign(sym, std::move(deduped));
}

bool FlowState::operator==(const FlowState& other) const {
  if (unsafe_depth != other.unsafe_depth ||
      pinned_places.size() != other.pinned_places.size() ||
      pin_refs.size() != other.pin_refs.size() ||
      must_pin_refs.size() != other.must_pin_refs.size() ||
      ref_origins.size() != other.ref_origins.size()) {
    return false;
  }
  for (const auto& [sym, info] : pin_refs) {
    if (!other.pin_refs.contains(sym)) {
      return false;
    }
    (void)info;
  }
  for (const int sym : must_pin_refs) {
    if (!other.must_pin_refs.contains(sym)) {
      return false;
    }
  }
  for (const auto& [sym, origs] : ref_origins) {
    const auto it = other.ref_origins.find(sym);
    if (it == other.ref_origins.end() || !origin_list_eq(it->second, origs)) {
      return false;
    }
  }
  for (size_t i = 0; i < pinned_places.size(); ++i) {
    if (pinned_places[i].symbol != other.pinned_places[i].symbol ||
        pinned_places[i].steps != other.pinned_places[i].steps) {
      return false;
    }
  }
  return true;
}

void FlowState::add_pinned(TrackedPlace p) {
  for (const auto& existing : pinned_places) {
    if (existing.symbol == p.symbol && existing.steps == p.steps) {
      return;
    }
  }
  pinned_places.push_back(std::move(p));
}

void FlowState::join_from(const FlowState& incoming) {
  unsafe_depth = std::min(unsafe_depth, incoming.unsafe_depth);
  for (const auto& p : incoming.pinned_places) {
    add_pinned(p);
  }
  for (const auto& [sym, info] : incoming.pin_refs) {
    pin_refs.try_emplace(sym, info);
  }
  std::erase_if(must_pin_refs, [&](int sym) {
    return !incoming.must_pin_refs.contains(sym);
  });
  // Intersect tracked origin keys so an untracked path invalidates the ref's
  // origin; for keys tracked on all paths, unite origin targets so pinning
  // pins every possible target.
  for (auto it = ref_origins.begin(); it != ref_origins.end();) {
    const auto inc = incoming.ref_origins.find(it->first);
    if (inc == incoming.ref_origins.end()) {
      it = ref_origins.erase(it);
    } else {
      merge_origins(it->second, inc->second);
      ++it;
    }
  }
}

const TrackedPlace* FlowState::find_overlap(const TrackedPlace& p) const {
  for (const auto& existing : pinned_places) {
    if (places_overlap(existing, p)) {
      return &existing;
    }
  }
  return nullptr;
}

void FlowState::clear_place(const TrackedPlace& overwritten) {
  if (std::ranges::any_of(overwritten.steps, [](const PlaceStep& s) {
        return s.kind == PlaceStep::Kind::ArrayElem;
      })) {
    // Writing to arr[i] leaves sibling elements arr[j] pinned.
    return;
  }
  std::erase_if(pinned_places, [&](const TrackedPlace& existing) {
    return place_within_or_equal(overwritten, existing);
  });
}

void FlowState::erase_symbol(int sym) {
  if (sym < 0) {
    return;
  }
  std::erase_if(pinned_places,
                [&](const TrackedPlace& p) { return p.symbol == sym; });
  pin_refs.erase(sym);
  must_pin_refs.erase(sym);
  ref_origins.erase(sym);
}

}  // namespace Agni::pinning::detail
