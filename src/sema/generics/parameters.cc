#include "sema/generics/parameters.h"

#include <algorithm>
#include <cstddef>
#include <set>
#include <string>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {
bool TypeMentionsParameter(const Type& t) {
  // RF2.d.6 (F-035): `ArenaList<&Fn(&mut Pass<T>)>` is parametric through the
  // Fn leaf's params, so a generic body's clone substitutes it.
  return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
         (t.form == Type::Array && t.length_expr != nullptr) ||
         (t.element && TypeMentionsParameter(*t.element)) ||
         (t.error && TypeMentionsParameter(*t.error)) ||
         ((t.signature_leaf() || t.is_tuple_type()) &&
          std::ranges::any_of(*t.params, [](const Type& p) {
            return TypeMentionsParameter(p);
          }));
}

namespace {
// Functions additionally reject names that would mask a module alias.
// Validate parameters in declaration order so the first failure is stable.
void ValidateParameter(const Unit& unit, const GenericParam& p,
                       std::set<std::string>& names, bool function) {
  auto& source = *unit.source;
  if (p.const_type && (p.const_type->form != Type::Named ||
                       p.const_type->args || !p.const_type->integer())) {
    RecordThreadStop(source, "E0102",
                     "const parameter '" + p.name +
                         "' needs an integer type (`const " + p.name +
                         ": usize`)",
                     p.span);
    return;
  }
  if (!names.insert(p.name).second) {
    RecordThreadStop(source, "E0101",
                     "duplicate type parameter '" + p.name + "'", p.span);
    return;
  }
  if (function && unit.imports.contains(p.name)) {
    std::string message = "type parameter '";
    message.append(p.name).append("' is named like the module alias '");
    message.append(p.name).append("'; rename one");
    RecordThreadStop(source, "E0101", std::move(message), p.span);
    return;
  }
  Type probe{p.name};
  if (probe.bits() || p.name == "void" || p.name == "Self") {
    RecordThreadStop(
        source, "E0102",
        "type parameter '" + p.name + "' shadows a builtin type", p.span);
    return;
  }
}
}  // namespace

// A parameter's spelling alone cannot distinguish two methods' V (only one may
// be Copy). A package-qualified module and source position survive hydration
// and root rechecking.
Type ScopedParameter(const Unit& unit, Span site, const std::string& name) {
  Type t{name};
  t.form = Type::Parameter;
  t.parameter_scope = unit.module.name + ':' + std::to_string(site.m_Start);
  return t;
}

void RefuseMemberGenerics(Source& source,
                          const std::vector<GenericParam>& generics,
                          const char* kind) {
  if (!generics.empty()) {
    RecordThreadStop(source, "E0901",
                     std::string("generic ") + kind + " are not supported",
                     generics.front().span);
    return;
  }
}

// Bounds are resolved in the signature pass, once all interfaces are declared.
void DeclareGenerics(const Unit& unit, Function& f) {
  if (f.generics.empty()) {
    return;
  }
  std::set<std::string> names;
  for (size_t i = 0; i < f.generics.size(); ++i) {
    auto& p = f.generics[i];

    ValidateParameter(unit, p, names, /*function=*/true);
    if (HasThreadBail()) {
      return;
    }
    // Lifted closures retain the enclosing parameter's declaration site. A
    // method inherits its owner's declaration unchanged unless it re-spells the
    // bounds (including a narrowing of linear). In that case all owner
    // parameters belong to the new binder. Synthetic sealed receivers use the
    // method's own site.
    Span site = p.span;
    if (i < f.owner_bounds.size()) {
      site = f.owner_bounds[i].span;
    } else if (p.span.m_End == 0 ||
               (f.conformance_statement && i < f.owner_generics)) {
      site = f.span;
    }
    p.type = ScopedParameter(unit, site, p.name);
  }
}

bool DeclareTypeGenerics(const Unit& unit, std::vector<GenericParam>& generics,
                         bool allow_const) {
  auto& source = *unit.source;
  std::set<std::string> names;
  for (auto& p : generics) {
    // D484: struct / enum const params take integer types; alias ones wait
    // (c6).
    if (p.const_type && !allow_const) {
      RecordThreadStop(source, "E0901",
                       "const parameters on generic aliases are not checked yet",
                       p.span);
      return false;
    }

    ValidateParameter(unit, p, names, /*function=*/false);
    if (HasThreadBail()) {
      return false;
    }
    p.type = ScopedParameter(unit, p.span, p.name);
  }
  return !generics.empty();
}

// R5c.1 (D-R5c.11): a bounded member `fn Owner<T: B>.m` names every owner
// param, in order, by its declared name and adds bounds to them (the member
// answers only instances meeting them; a call on another instance is E0414).
// Anything else re-spelled is E0419.
bool ConstHeadParamMatches(const GenericParam& decl, const GenericParam& head) {
  if (decl.name != head.name || head.linear || head.ref || head.fn_bound ||
      !head.bounds.empty()) {
    return false;
  }
  if (!head.const_type) {
    return true;
  }
  return head.const_type->form == Type::Named && !head.const_type->args &&
         head.const_type->name == decl.const_type->name;
}
void MergeOwnerBounds(const Function& f, const std::string& owner,
                      std::vector<GenericParam>& generics, Source* source) {
  bool fits = f.owner_bounds.size() == generics.size();
  for (size_t i = 0; fits && i < generics.size(); ++i) {
    const auto& written = f.owner_bounds[i];
    // RF2.d.3 (D1071): `linear` may be re-spelled only where the owner declares
    // it; leaving it out narrows the member to non-linear arguments (see
    // below).
    fits = generics[i].const_type
               ? ConstHeadParamMatches(generics[i], written)
               : (written.name == generics[i].name && !written.const_type &&
                  (!written.linear || generics[i].linear) && !written.ref &&
                  !written.fn_bound);
  }
  if (!fits) {
    if (source) {
      std::string params;
      for (const auto& g : generics) {
        params += params.empty() ? "" : ", ";
        params += g.name;
      }
      std::string message = "a bounded member re-spells every parameter of ";
      message += owner;
      message += '<';
      message += params;
      message += ">, in order, only to add bounds (`fn ";
      message += owner;
      message += '<';
      message += generics.empty() ? std::string("T") : generics[0].name;
      message += ": ops::Eq";
      message += generics.size() > 1 ? ", ..>." : ">.";
      message += f.name.substr(f.name.find('.') + 1);
      message += "`)";
      RecordThreadStop(*source, "E0419", std::move(message),
                       f.owner_bounds_span);
    }
    return;
  }
  for (size_t i = 0; i < generics.size(); ++i) {
    auto& p = generics[i];
    const auto& written = f.owner_bounds[i];
    // D1071: `fn List<T>.clear` on `struct List<linear T>` would drop linear
    // elements, so a re-spelled param without `linear` admits only non-linear
    // arguments (E0126).
    if (!p.const_type) {
      p.linear = written.linear;
    }
    p.bound_args.resize(p.bounds.size());
    for (size_t j = 0; j < written.bounds.size(); ++j) {
      p.bounds.push_back(written.bounds[j]);
      p.bound_args.push_back(
          j < written.bound_args.size() ? written.bound_args[j] : nullptr);
    }
  }
}

bool NeedsSubstitution(const Type& t) {
  return t.form == Type::Parameter || (t.traits && t.traits->parametric) ||
         (t.form == Type::Array && t.length_expr != nullptr) ||
         (t.element && NeedsSubstitution(*t.element)) ||
         (t.error && NeedsSubstitution(*t.error)) ||
         (t.params && std::ranges::any_of(*t.params, [](const Type& p) {
            return NeedsSubstitution(p);
          }));
}

}  // namespace Agni
