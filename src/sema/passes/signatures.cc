#include "sema/passes/signatures.h"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/stop.h"
#include "language/lang_items.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/program.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

namespace {
// Whether `t` names type parameter `name` anywhere (instances via their args).
bool NamesParameter(const Program& program, const Type& t,
                    const std::string& name) {
  if (t.form == Type::Parameter) {
    return t.name == name;
  }
  if (t.params) {
    for (const auto& p : *t.params) {
      if (NamesParameter(program, p, name)) {
        return true;
      }
    }
  }
  if (t.form == Type::Named && t.traits && t.traits->parametric) {
    const std::vector<Type>* args = nullptr;
    if (auto s = program.structures->find(t.name.str());
        s != program.structures->end()) {
      args = &s->second->instance_args;
    } else if (auto e = program.enumerations->find(t.name);
               e != program.enumerations->end()) {
      args = &e->second->instance_args;
    }
    if (!args) {
      return true;  // unknown parametric shape: assume it does
    }
    for (const auto& a : *args) {
      if (NamesParameter(program, a, name)) {
        return true;
      }
    }
  }
  return (t.element && NamesParameter(program, *t.element, name)) ||
         (t.error && NamesParameter(program, *t.error, name));
}
}  // namespace

namespace {
SemaBailKind RecordRuleStop(
    Source& source, diagnostic_rules::Rule rule, Span span, std::string message,
    std::string operation, std::string note, std::string place = {},
    std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) {
  auto d = diagnostic_rules::error(source, rule, span, std::move(message),
                                   std::move(operation), std::move(note));
  auto& facts = *d.facts;
  facts.place = std::move(place);
  for (const auto& item : origins) {
    if (item.span.start < item.span.end && item.span.end <= source.text.size()) {
      facts.origin.push_back(
          {item.role, source.locate(item.span), item.message});
    }
  }
  return RecordStop(source, std::move(d));
}
}  // namespace

SemaBailKind ValidateCallerParameters(const Program& program, Source& source,
                                      const std::vector<Parameter>& parameters,
                                      bool is_c_abi) {
  for (size_t i = 0; i < parameters.size(); ++i) {
    if (!program.is_lang_item(LangItem::Caller, parameters[i].type)) {
      continue;
    }
    if (is_c_abi) {
      return FailNonThrowing(
          source, "E0881",
          "an extern or export C function cannot take `std::source::Caller`",
          parameters[i].span);
    } else if (i + 1 != parameters.size()) {
      return FailNonThrowing(
          source, "E0881",
          "`std::source::Caller` must be the last parameter (and "
          "appears at most once)",
          parameters[i].span);
    }
  }
  return SemaBailKind::kNone;
}

void ValidateFnBoundLending(Source& source, const GenericParam& p,
                            const std::string& path, const Type& fn_res) {
  if (!p.fn_bound_lending) {
    return;
  }
  SemaBailKind bail = SemaBailKind::kNone;
  if (path == "FnOnce") {
    bail = RecordRuleStop(
        source, diagnostic_rules::borrow_invalid_input, p.span,
        "'from self' is not valid on an `FnOnce` bound", "declare-source",
        "Use `Fn` or `FnMut` when the returned borrow lives in `&self` / `&mut "
        "self` "
        "(`FnOnce` consumes `self`).",
        "self");
  } else if (!fn_res.contains_borrow()) {
    bail = RecordRuleStop(
        source, diagnostic_rules::borrow_source_without_borrow, p.span,
        "'from' requires a borrowed result", "declare-source",
        "Remove `from self` when the callable result owns its data.", "self");
  }
  if (bail != SemaBailKind::kNone) {
#if defined(__cpp_exceptions)
    // Wave R6e: remove once sema/generics/bounds.cc migrates to non-throwing
    throw Stop{};
#endif
  }
}

// R4d d3 slice 2 (D747): a closure type argument holds the closure's loans, so
// a Fn-bounded parameter F appears in the signature only as a whole parameter
// `F`, `&F` or
// `&mut F`: never in the result or inside another type, so no instance can
// return or store the closure past the call (its loans end with the call, like
// any by-value argument).
SemaBailKind CheckClosureParameters(const Program& program, Source& source,
                                    const Function& f) {
  for (const auto& g : f.generics) {
    if (!g.fn_signature || g.ref || g.transfer_bound) {
      continue;
    }
    if (NamesParameter(program, f.result, g.name)) {
      return RecordRuleStop(
          source, diagnostic_rules::borrow_escaping_closure, f.span,
          "closure type parameter '" + g.name +
              "' cannot escape through the result (a closure borrows "
              "its captures for the call only)",
          "declare-result",
          "Keep the borrowed closure inside the call or return a "
          "closure that owns its captures.",
          g.name);
    }
    for (const auto& parameter : f.parameters) {
      const Type& t = parameter.type;
      const bool whole = t.form == Type::Parameter ||
                         (t.reference() && t.element->form == Type::Parameter);
      if (!whole && NamesParameter(program, t, g.name)) {
        return RecordRuleStop(
            source, diagnostic_rules::borrow_nested_closure, parameter.span,
            "closure type parameter '" + g.name +
                "' may only be a whole parameter type (" + g.name + ", &" +
                g.name + " or &mut " + g.name + ")",
            "declare-parameter", "Pass the closure directly or by reference.",
            parameter.name);
      }
    }
  }
  return SemaBailKind::kNone;
}

// R4-14 s3: a requirement's `from` names follow the module-fn rules (each a
// distinct borrowed parameter); unchecked, an unknown name silently fell back
// to the receiver.
SemaBailKind CheckRequirementSources(Source& source, const Interface& interface,
                                     const Function& r,
                                     const RequirementParts& requirement_parts) {
  if (r.borrow_from.empty()) {
    return SemaBailKind::kNone;
  }
  const auto borrowed = [&](const Type& t) {
    const auto found = requirement_parts.find({&interface, &t});
    return t.contains_borrow() || (found != requirement_parts.end() &&
                                   found->second.contains_borrow());
  };
  std::vector<size_t> seen;

  const auto check_name = [&](const std::string& name) -> SemaBailKind {
    std::optional<size_t> index;
    for (size_t i = 0; i < r.parameters.size(); ++i) {
      if (r.parameters[i].name == name) {
        index = i;
        break;
      }
    }
    if (!index || !borrowed(r.parameters[*index].type)) {
      return RecordRuleStop(
          source, diagnostic_rules::borrow_invalid_input, r.span,
          "'from' must name a borrowed input", "declare-source",
          "Name a borrowed parameter that can supply the returned reference.",
          name,
          {{"declaration", index ? r.parameters[*index].span : Span{},
            "this parameter does not carry a borrow"}});
    }
    if (std::find(seen.begin(), seen.end(), *index) != seen.end()) {
      return RecordRuleStop(source, diagnostic_rules::borrow_duplicate_input,
                            r.span, "'from' names an input more than once",
                            "declare-source",
                            "List each borrowed input only once.", name,
                            {{"declaration", r.parameters[*index].span,
                              "this input was already listed"}});
    }
    seen.push_back(*index);
    return SemaBailKind::kNone;
  };
  if (const auto bail = check_name(r.borrow_from);
      bail != SemaBailKind::kNone) {
    return bail;
  }
  for (const auto& name : r.borrow_from_more) {
    if (const auto bail = check_name(name); bail != SemaBailKind::kNone) {
      return bail;
    }
  }
  return SemaBailKind::kNone;
}

// DF.3b (D124): whether `t` names `Self.X` for an associated type X declared
// `ref type`.
bool MentionsRefAssociated(const Interface& interface, const Type& t) {
  if (t.form == Type::Named && t.name.starts_with("Self.")) {
    const auto name = t.name.str().substr(5);
    return std::ranges::any_of(interface.types, [&](const auto& a) {
      return a.name == name && a.ref;
    });
  }
  return (t.element && MentionsRefAssociated(interface, *t.element)) ||
         (t.error && MentionsRefAssociated(interface, *t.error));
}
// DF.3b (D124, K15): a result typed `Self.X` (X ref) depends on the loans the
// `self` value holds, never on the call's receiver borrow: the impl must name a
// field (`from self.rest`); `from self` (explicit or default) would lend the
// receiver (E0204).

SemaBailKind CheckLendingImplementation(Source& source,
                                        const Interface& interface,
                                        const Function& r, const Function& f) {
  if (!MentionsRefAssociated(interface, r.result) ||
      !f.result.contains_borrow()) {
    return SemaBailKind::kNone;
  }
  if (f.parameters.empty() || f.parameters[0].name != "self" ||
      f.borrow_from != "self" || f.borrow_from_fields.empty() ||
      !f.borrow_from_more.empty()) {
    return RecordRuleStop(
        source, diagnostic_rules::borrow_lending_implementation, f.span,
        "a `ref type` result borrows only the loans `self` holds, not `self` "
        "itself (a lending impl); write `from self.field` naming a borrowed "
        "field",
        "declare-source", "Name the borrowed field that supplies this result.",
        f.borrow_from);
  }
  return SemaBailKind::kNone;
}
// DF.3b (D124): a generic body ties a bound call's `I.X` result (X ref) to the
// receiver, so the requirement itself must name the receiver as the source
// (default or `from self`, no `from a, b`); otherwise an impl `from self.m`
// would be called as if it borrowed a key (E0204).
SemaBailKind CheckLendingRequirement(Source& source, const Interface& interface,
                                     const Function& r) {
  if (!MentionsRefAssociated(interface, r.result)) {
    return SemaBailKind::kNone;
  }
  const bool receiver = !r.parameters.empty() && r.parameters[0].name == "self";
  if (!receiver || (!r.borrow_from.empty() && r.borrow_from != "self") ||
      !r.borrow_from_more.empty()) {
    return RecordRuleStop(
        source, diagnostic_rules::borrow_lending_requirement, r.span,
        "a requirement whose result names a `ref type` borrows the receiver: "
        "take `self` and write no `from` (or `from self`)",
        "declare-source", "Take a receiver and tie the result to it.",
        r.borrow_from);
  }
  return SemaBailKind::kNone;
}

}  // namespace crux
