#include "borrow/Pinning.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "borrow/PinningInternal.hpp"
#include "diagnostic_rules.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni::pinning {
namespace detail {

const Function* find_iface_requirement(const Interface* iface,
                                       std::string_view name) {
  if (!iface) {
    return nullptr;
  }
  for (const auto& req : iface->requirements) {
    if (req.name == name) {
      return &req;
    }
  }
  return nullptr;
}

FnLookup build_fn_lookup(const Program& program) {
  FnLookup out;
  out.op_iface = program.lang_interface(LangItem::Operation);
  for (const auto& [key, val] : program.conformance_methods) {
    if (!val.first) {
      continue;
    }
    const Interface* iface = std::get<0>(key);
    const std::string& req_name = std::get<3>(key);
    if (out.op_iface && iface == out.op_iface && req_name == "poll") {
      out.op_poll_fns.insert(val.first);
    }
    if (const Function* req = find_iface_requirement(iface, req_name)) {
      auto& reqs = out.conformance_impl_to_req[val.first];
      if (std::ranges::find(reqs, req) == reqs.end()) {
        reqs.push_back(req);
      }
    }
  }
  for (const auto& u : program.units) {
    if (!u) {
      continue;
    }
    for (const auto& f : u->module.functions) {
      if (!f.link_name.empty()) {
        out.by_link.try_emplace(f.link_name, &f);
      }
      if (!f.name.empty()) {
        out.by_name.try_emplace(f.name, &f);
      }
    }
    for (const auto& fp : u->module.synthesized_methods) {
      if (!fp) {
        continue;
      }
      if (!fp->link_name.empty()) {
        out.by_link.try_emplace(fp->link_name, fp.get());
      }
    }
  }
  for (const auto& fp : program.async_polls) {
    if (!fp) {
      continue;
    }
    if (!fp->link_name.empty()) {
      out.by_link.try_emplace(fp->link_name, fp.get());
    }
    if (fp->async_body) {
      out.op_poll_fns.insert(fp.get());
    }
  }
  for (const auto& [iface, target] : program.conformances) {
    if (iface && (iface->name == "Copy" || iface->name == "Plain")) {
      out.copy_or_plain_nominals.insert(target);
    }
  }
  return out;
}

bool is_operation_poll_fn(const Program& program, const FnLookup& lookup,
                          const Function* f) {
  if (!f || !f->receiver || f->parameters.empty() ||
      f->parameters[0].type.form != Type::MutableReference) {
    return false;
  }
  if (f->conformance_qualifier && lookup.op_iface &&
      f->conformance_qualifier->name == "Operation") {
    return f->name.ends_with(".poll");
  }
  if (lookup.op_poll_fns.contains(f)) {
    return true;
  }
  if (!lookup.op_iface) {
    return false;
  }
  const bool name_is_poll = f->name == "poll" || f->name.ends_with(".poll") ||
                            f->name.ends_with(".Operation.poll");
  if (!name_is_poll) {
    return false;
  }
  const Type* recv_elem = f->parameters[0].type.element.get();
  if (!recv_elem) {
    return false;
  }
  const std::string rname = recv_elem->name.str();
  if (program.conformances.contains({lookup.op_iface, rname}) ||
      program.conformance_conditions.contains({lookup.op_iface, rname})) {
    return true;
  }
  const auto lt = rname.find('<');
  if (lt != std::string::npos) {
    const std::string base = rname.substr(0, lt);
    return program.conformances.contains({lookup.op_iface, base}) ||
           program.conformance_conditions.contains({lookup.op_iface, base});
  }
  return false;
}

bool is_pin_parameter(const Program& program, const FnLookup& lookup,
                      const PinParamOverride* overrides, const Function* callee,
                      size_t idx, const Expr* call_expr) {
  if (callee && idx < callee->parameters.size() &&
      callee->parameters[idx].pinning) {
    return true;
  }
  if (callee) {
    if (const auto it = lookup.conformance_impl_to_req.find(callee);
        it != lookup.conformance_impl_to_req.end()) {
      for (const Function* req : it->second) {
        if (req && idx < req->parameters.size() &&
            req->parameters[idx].pinning) {
          return true;
        }
      }
    }
  }
  if (overrides && callee) {
    if (!callee->link_name.empty()) {
      if (const auto it = overrides->pin_params.find(callee->link_name);
          it != overrides->pin_params.end() &&
          std::ranges::find(it->second, idx) != it->second.end()) {
        return true;
      }
    }
    if (const auto it = overrides->pin_params.find(callee->name);
        it != overrides->pin_params.end() &&
        std::ranges::find(it->second, idx) != it->second.end()) {
      return true;
    }
  }
  if (call_expr && !call_expr->text.empty()) {
    const Interface* iface = call_expr->bound_interface
                                 ? call_expr->bound_interface
                                 : call_expr->dyn_interface;
    if (iface) {
      if (const Function* req = find_iface_requirement(iface, call_expr->text);
          req && idx < req->parameters.size() && req->parameters[idx].pinning) {
        return true;
      }
    }
    if (idx == 0 && lookup.op_iface && iface == lookup.op_iface &&
        call_expr->text == "poll") {
      return true;
    }
  }
  if (idx == 0 && is_operation_poll_fn(program, lookup, callee)) {
    return true;
  }
  return false;
}

}  // namespace detail

FixedIndex compute_fixed_types(const Program& program) {
  FixedIndex index;
  std::vector<const Structure*> all_structs;
  std::vector<const Enumeration*> all_enums;

  auto note_struct = [&](const Structure* st) {
    if (!st) {
      return;
    }
    all_structs.push_back(st);
    const Function* async_src =
        st->async_fn ? st->async_fn
                     : (st->instance_of ? st->instance_of->async_fn : nullptr);
    if (async_src || detail::has_task_fixed_ann(st->annotations) ||
        (st->instance_of && detail::has_task_fixed_ann(st->instance_of->annotations))) {
      index.fixed_structs.insert(st);
    }
  };
  auto note_enum = [&](const Enumeration* en) {
    if (!en) {
      return;
    }
    all_enums.push_back(en);
    if (detail::has_task_fixed_ann(en->annotations) ||
        (en->instance_of && detail::has_task_fixed_ann(en->instance_of->annotations))) {
      index.fixed_enums.insert(en);
    }
  };

  for (const auto& u : program.units) {
    if (!u) {
      continue;
    }
    for (const auto& s : u->module.structures) {
      note_struct(&s);
    }
    for (const auto& e : u->module.enumerations) {
      note_enum(&e);
    }
  }
  for (const auto& s : program.structure_instances) {
    note_struct(s.get());
  }
  for (const auto& s : program.tuple_structures) {
    note_struct(s.get());
  }
  for (const auto& s : program.closure_environments) {
    note_struct(s.get());
  }
  for (const auto& e : program.enumeration_instances) {
    note_enum(e.get());
  }
  for (const auto& e : program.result_shapes) {
    note_enum(e.get());
  }

  bool changed = true;
  while (changed) {
    changed = false;
    for (const Structure* st : all_structs) {
      if (st->c_opaque || index.fixed_structs.contains(st)) {
        continue;
      }
      for (const auto& f : st->fields) {
        if (detail::is_fixed_step(program, index.fixed_structs, index.fixed_enums,
                          f.type)) {
          index.fixed_structs.insert(st);
          changed = true;
          break;
        }
      }
    }
    for (const Enumeration* en : all_enums) {
      if (index.fixed_enums.contains(en)) {
        continue;
      }
      for (const auto& v : en->variants) {
        if (v.inactive) {
          continue;
        }
        const bool hit = std::ranges::any_of(v.fields, [&](const Field& f) {
          return detail::is_fixed_step(program, index.fixed_structs, index.fixed_enums,
                               f.type);
        });
        if (hit) {
          index.fixed_enums.insert(en);
          changed = true;
          break;
        }
      }
    }
  }
  return index;
}

bool is_fixed_type(const Program& program, const FixedIndex& index,
                   const Type& type) {
  return detail::is_fixed_step(program, index.fixed_structs, index.fixed_enums, type);
}

PinKind classify_type(const Program& program, const FixedIndex& index,
                      const Type& type, const Function* current_fn) {
  if (is_fixed_type(program, index, type)) {
    return PinKind::Fixed;
  }
  if (current_fn) {
    std::unordered_set<const void*> visiting;
    if (detail::contains_maybe_fixed_param(program, index, type, current_fn, nullptr,
                                   nullptr, visiting, 0)) {
      return PinKind::MaybeFixed;
    }
  }
  return PinKind::NonFixed;
}

std::vector<std::string> audit_fixed_mut_methods(
    const Program& program, const PinParamOverride* overrides) {
  const FixedIndex index = compute_fixed_types(program);
  const detail::FnLookup lookup = detail::build_fn_lookup(program);
  std::vector<std::string> out;
  for (const auto& u : program.units) {
    if (!u) {
      continue;
    }
    for (const auto& f : u->module.functions) {
      if (!f.receiver || f.parameters.empty() ||
          f.parameters[0].type.form != Type::MutableReference ||
          !f.parameters[0].type.element) {
        continue;
      }
      if (detail::is_pin_parameter(program, lookup, overrides, &f, 0)) {
        continue;
      }
      const Type& recv = *f.parameters[0].type.element;
      bool is_op_or_fixed = is_fixed_type(program, index, recv);
      if (!is_op_or_fixed) {
        std::unordered_set<const void*> visiting;
        is_op_or_fixed = detail::contains_maybe_fixed_param(
            program, index, recv, &f, nullptr, nullptr, visiting, 0, true);
      }
      if (is_op_or_fixed) {
        out.push_back(u->module.name + "::" + f.name);
      }
    }
  }
  std::sort(out.begin(), out.end());
  return out;
}

namespace {

void check_fn_pin_signature(Source& src, const detail::FnLookup& lookup,
                            const Function& fn) {
  for (const auto& p : fn.parameters) {
    if (p.pinning && p.type.form != Type::MutableReference) {
      auto d = diagnostic_rules::error(
          src, diagnostic_rules::pin_non_pin_mut,
          p.span.m_Start < p.span.m_End ? p.span : fn.span,
          "pin parameter '" + p.name + "' must have '&mut' type",
          "pin.signature", "Pin parameters accept '&mut T' references only.");
      src.m_Diagnostics.push_back(std::move(d));
    }
  }
  if (const auto it = lookup.conformance_impl_to_req.find(&fn);
      it != lookup.conformance_impl_to_req.end()) {
    for (const Function* req_ptr : it->second) {
      if (!req_ptr) {
        continue;
      }
      const Function& req = *req_ptr;
      const size_t n = std::min(fn.parameters.size(), req.parameters.size());
      for (size_t i = 0; i < n; ++i) {
        if (fn.parameters[i].pinning && !req.parameters[i].pinning) {
          const Parameter& p = fn.parameters[i];
          auto d = diagnostic_rules::error(
              src, diagnostic_rules::pin_non_pin_mut,
              p.span.m_Start < p.span.m_End ? p.span : fn.span,
              "conformance method parameter '" + p.name +
                  "' cannot add 'pin' when interface requirement '" + req.name +
                  "' does not mark it 'pin'",
              "pin.signature",
              "Interface conformance methods inherit 'pin' from their "
              "requirement and "
              "cannot add extra 'pin' constraints.");
          src.m_Diagnostics.push_back(std::move(d));
        }
      }
    }
  }
}

void check_pin_signatures_in_unit(Source& src, const Module& mod,
                                  const detail::FnLookup& lookup) {
  for (const auto& iface : mod.interfaces) {
    for (const auto& req : iface.requirements) {
      check_fn_pin_signature(src, lookup, req);
    }
  }
  for (const auto& f : mod.functions) {
    if (!f.poisoned) {
      check_fn_pin_signature(src, lookup, f);
    }
  }
  for (const auto& fp : mod.synthesized_methods) {
    if (fp && !fp->poisoned) {
      check_fn_pin_signature(src, lookup, *fp);
    }
  }
}

}  // namespace

size_t check_pin_signatures(const Program& program) {
  const detail::FnLookup lookup = detail::build_fn_lookup(program);
  size_t total_emitted = 0;
  for (const auto& unit : program.units) {
    if (!unit || !unit->source || unit->snapshot_hydrated) {
      continue;
    }
    Source& src = *unit->source;
    const size_t before = src.m_Diagnostics.size();
    check_pin_signatures_in_unit(src, unit->module, lookup);
    total_emitted += src.m_Diagnostics.size() - before;
  }
  return total_emitted;
}

size_t check_pinning(Program& program, Source& root_source,
                     const PinParamOverride* overrides) {
  (void)root_source;
  const FixedIndex index = compute_fixed_types(program);
  const detail::FnLookup lookup = detail::build_fn_lookup(program);
  size_t total_emitted = 0;

  for (const auto& unit : program.units) {
    if (!unit || !unit->source || unit->snapshot_hydrated) {
      continue;
    }
    Source& src = *unit->source;
    const size_t before = src.m_Diagnostics.size();
    check_pin_signatures_in_unit(src, unit->module, lookup);

    // P5: Fixed types cannot implement or promise Copy or Plain.
    for (const auto& st : unit->module.structures) {
      if (!index.fixed_structs.contains(&st)) {
        continue;
      }
      const bool bad_copy = st.promised_copy || st.promised_plain ||
                            !st.copy_needs.empty() || !st.plain_needs.empty() ||
                            lookup.copy_or_plain_nominals.contains(st.name) ||
                            lookup.copy_or_plain_nominals.contains(
                                unit->module.name + "." + st.name);
      if (bad_copy) {
        auto d = diagnostic_rules::error(
            src, diagnostic_rules::pin_copy_trait, st.span,
            "fixed type '" + st.name + "' cannot implement 'Copy' or 'Plain'",
            "pin.trait",
            "Self-referential async frames and '@task::fixed' types must "
            "remain at a "
            "single address and cannot be bitwise copied.");
        if (d.m_Facts) {
          d.m_Facts->m_Place = st.name;
        }
        src.m_Diagnostics.push_back(std::move(d));
      }
    }
    for (const auto& en : unit->module.enumerations) {
      if (!index.fixed_enums.contains(&en)) {
        continue;
      }
      const bool bad_copy = en.promised_copy || en.promised_plain ||
                            !en.copy_needs.empty() || !en.plain_needs.empty() ||
                            lookup.copy_or_plain_nominals.contains(en.name) ||
                            lookup.copy_or_plain_nominals.contains(
                                unit->module.name + "." + en.name);
      if (bad_copy) {
        auto d = diagnostic_rules::error(
            src, diagnostic_rules::pin_copy_trait, en.span,
            "fixed enum '" + en.name + "' cannot implement 'Copy' or 'Plain'",
            "pin.trait",
            "Fixed enums holding immovable values cannot be bitwise copied.");
        if (d.m_Facts) {
          d.m_Facts->m_Place = en.name;
        }
        src.m_Diagnostics.push_back(std::move(d));
      }
    }

    // Flow-sensitive per-function CFG verification (P1-P4 + base no-move).
    for (const auto& f : unit->module.functions) {
      if (f.poisoned || f.partial_body || f.summary_skipped ||
          f.lazy_body.m_End != 0 || f.c_abi == Function::CAbi::Extern ||
          f.builtin) {
        continue;
      }
      detail::FunctionPinChecker checker(program, index, lookup, overrides, src, f);
      checker.run();
    }
    for (const auto& fp : unit->module.synthesized_methods) {
      if (!fp || fp->poisoned || fp->partial_body || fp->summary_skipped ||
          fp->lazy_body.m_End != 0 || fp->c_abi == Function::CAbi::Extern ||
          fp->builtin) {
        continue;
      }
      detail::FunctionPinChecker checker(program, index, lookup, overrides, src, *fp);
      checker.run();
    }
    total_emitted += src.m_Diagnostics.size() - before;
  }
  return total_emitted;
}

}  // namespace Agni::pinning
