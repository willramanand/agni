#include "sema/generics/interface_bounds.h"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "sema/associated_types.h"
#include "sema/body/worker_context.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/substitution.h"
#include "sema/types/enum_backing.h"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// The nominal a conformance is recorded for: an instance's template (one impl
// covers every instance, D479), else the type itself.
std::string ConformanceKey(const Program& program, const Type& type) {
  if (type.form == Type::Optional) {
    return "Option";
  }
  if (type.form == Type::Result) {
    return "Result";
  }
  if (auto s = program.structures->find(type.name);
      s != program.structures->end() && s->second->instance_of) {
    return s->second->instance_of->type.name.str();
  }
  if (auto e = program.enumerations->find(type.name);
      e != program.enumerations->end() && e->second->instance_of) {
    return e->second->instance_of->type.name.str();
  }
  return type.name.str();
}
// c7f (D740, user 2026-11-22): a bound on a std::ops operator interface with an
// associated `Output` (Add Sub Mul Div Rem Neg, bit ops, shifts; not Index /
// IndexMut) implies `Output = T` in the generic body, so `a + b + c` chains on
// T; an instance whose conformance has another Output is E0420 at the
// instantiation site.
bool OutputIsSelf(const Program& program, const Interface* interface) {
  const auto role = program.operator_role(interface);
  if (role == LangItem::Count || role == LangItem::Index ||
      role == LangItem::IndexMut) {
    return false;
  }
  return std::ranges::any_of(interface->types,
                             [](const auto& a) { return a.name == "Output"; });
}
// R4c c7 slice 3 (spec 11 Operators, D735): the std::ops interfaces a builtin
// scalar meets through its built-in operators. Integers: Eq, Order, arithmetic,
// bit ops (Neg signed only); floats: Eq + `+ - * /` + Neg, never Order (NaN,
// spec 11) or Rem (no float `%`); bool: Eq.
bool BuiltinOperatorConformance(const Program& program, const Type& type,
                                const Interface* interface) {
  const auto role = program.operator_role(interface);
  if (type.form != Type::Named || role == LangItem::Count) {
    return false;
  }
  if (role == LangItem::Eq) {
    return type.numeric() || type.name == "bool" || type.character() ||
           BackedEnumeration(program, type) != nullptr;
  }
  if (type.character()) {
    return role == LangItem::Order;
  }
  if (type.floating()) {
    return role == LangItem::Add || role == LangItem::Sub ||
           role == LangItem::Mul || role == LangItem::Div ||
           role == LangItem::Neg;
  }
  if (!type.integer()) {
    return false;
  }
  if (role == LangItem::Neg) {
    return type.signed_int();
  }
  return role == LangItem::Order || role == LangItem::Add ||
         role == LangItem::Sub || role == LangItem::Mul ||
         role == LangItem::Div || role == LangItem::Rem ||
         role == LangItem::BitAnd || role == LangItem::BitOr ||
         role == LangItem::BitXor || role == LangItem::Shl ||
         role == LangItem::Shr || role == LangItem::BitNot;
}
namespace {
// Whether `type` names `Self` anywhere (element, error, generic arguments).
bool MentionsSelfType(const Type& type) {
  return type.name == "Self" ||
         (type.element && MentionsSelfType(*type.element)) ||
         (type.error && MentionsSelfType(*type.error)) ||
         (type.params && std::ranges::any_of(*type.params, [](const Type& p) {
            return MentionsSelfType(p);
          }));
}
// SO.2 slice 2 (D938, D-B8): an interface whose every requirement only reads
// through a `self: &Self` receiver and names `Self` nowhere else (no associated
// types / consts, no generics, no static or by-value fns, no `other: &Self`).
bool ReadsThroughSharedSelf(const Interface* interface) {
  return interface && !interface->requirements.empty() &&
         interface->types.empty() && interface->constants.empty() &&
         interface->generics.empty() &&
         std::ranges::all_of(interface->requirements, [](const Function& f) {
           return !f.parameters.empty() && f.parameters[0].name == "self" &&
                  f.parameters[0].type.form == Type::SharedReference &&
                  f.generics.empty() && !MentionsSelfType(f.result) &&
                  std::all_of(f.parameters.begin() + 1, f.parameters.end(),
                              [](const Parameter& p) {
                                return !MentionsSelfType(p.type);
                              });
         });
}
}  // namespace
// Whether `type` satisfies interface bound `interface`: a checked impl, or (for
// a type parameter in scope) a bound of its own naming the same interface. The
// one place a bound is matched (supertraits extend it here).
bool SatisfiesInterface(Program& program, const Type& type,
                        const Interface* interface,
                        const std::string* specialization) {
  if (!interface) {
    return false;
  }
  if (BuiltinOperatorConformance(program, type, interface)) {
    return true;
  }
  // D-B8: `&T` / `&mut T` meets such a bound when `T` does (the instance's
  // calls read through the reference), so `fs::exists(&path)` /
  // `env::var_os(&name)` need no `.view()`.
  if (type.reference() && type.element && type.element->form == Type::Named &&
      ReadsThroughSharedSelf(interface)) {
    return SatisfiesInterface(program, *type.element, interface);
  }
  if (type.form == Type::Parameter) {
    bool met = false;
    EachNamedParameter(ActiveTypeParameters(program), type.name.str(),
                       [&](const GenericParam& p) {
                         for (const auto& [_, bound] : p.interfaces) {
                           met = met || bound == interface;
                         }
                       });
    return met;
  }
  if (program.conformances.contains({interface, type.name})) {
    return true;
  }
  const auto key = ConformanceKey(program, type);
  if (!program.conformances.contains({interface, key})) {
    return false;
  }
  // R5c.1 slice 3 (D-C294): a conditional conformance holds for the instances
  // whose args meet its head's bounds.
  const auto heads = program.conformance_conditions.find({interface, key});
  if (heads == program.conformance_conditions.end()) {
    return true;
  }
  // A query without an operand asks whether any specialization applies. Bound
  // matching and operator dispatch select a single specialization explicitly.
  if (!specialization && !interface->generics.empty()) {
    for (auto it = program.conformance_homes.lower_bound({interface, key, ""});
         it != program.conformance_homes.end() &&
         std::get<0>(it->first) == interface && std::get<1>(it->first) == key;
         ++it) {
      const bool met = SatisfiesInterface(program, type, interface,
                                          &std::get<2>(it->first));
      if (HasThreadBail()) {
        return false;
      }
      if (met) {
        return true;
      }
    }
    return false;
  }
  const auto conditions =
      heads->second.find(specialization ? *specialization : "");
  if (conditions == heads->second.end()) {
    return true;
  }
  const std::vector<Type>* args = nullptr;
  std::vector<Type> opt_args;
  if (type.form == Type::Optional && type.element) {
    opt_args.push_back(*type.element);
    args = &opt_args;
  } else if (type.form == Type::Result && type.element && type.error) {
    opt_args.push_back(*type.element);
    opt_args.push_back(*type.error);
    args = &opt_args;
  } else if (auto s = program.structures->find(type.name);
             s != program.structures->end()) {
    args = &s->second->instance_args;
  } else if (auto e = program.enumerations->find(type.name);
             e != program.enumerations->end()) {
    args = &e->second->instance_args;
  }
  if (!args) {
    return false;
  }
  for (size_t i = 0; i < conditions->second.size(); ++i) {
    for (const auto& [bound, written] : conditions->second[i]) {
      if (i >= args->size() ||
          !SatisfiesBound(program, (*args)[i], bound, written)) {
        return false;
      }
    }
  }
  return true;
}
// c7 slice 5 (D737): a bound with interface args (`T: ops::Mul<f32>`; omitted
// ones take their defaults, `Self` = the type) is met by the conformance with
// exactly those args (a Program::conformance_homes key), so `Mul<i32>` alone no
// longer meets `T: ops::Mul<f32>` nor `T: ops::Mul` (= `Mul<T>`). A builtin
// scalar meets it through its operator when every arg is the scalar itself; a
// type parameter through its own bound with the same args.
bool SatisfiesBound(Program& program, const Type& type,
                    const Interface* interface,
                    const std::vector<Type>& written) {
  if (!interface || interface->generics.empty()) {
    return SatisfiesInterface(program, type, interface);
  }
  if (type.form == Type::Parameter) {
    bool met = false;
    EachNamedParameter(ActiveTypeParameters(program), type.name.str(),
                       [&](const GenericParam& p) {
                         for (size_t j = 0; j < p.interfaces.size(); ++j) {
                           met =
                               met || (p.interfaces[j].second == interface &&
                                       (j < p.interface_args.size()
                                            ? p.interface_args[j]
                                            : std::vector<Type>{}) == written);
                         }
                       });
    return met;
  }
  if (BuiltinOperatorConformance(program, type, interface) &&
      std::ranges::all_of(written, [&](const Type& a) { return a == type; })) {
    return true;  // otherwise a statement conformance (`f32 impl ops::Mul<V>;`)
                  // may claim it
  }
  const auto exact = [&] {
    const auto operand = bound_arguments_text(*interface, written, type);
    return program.conformance_homes.contains(
               {interface, ConformanceKey(program, type), operand}) &&
           SatisfiesInterface(program, type, interface, &operand);
  };
  // A generic instance's conformance is keyed by its template (args may name
  // its params). Both Eq<Self> and Eq<Other<T>> need the concrete right operand
  // of this instance.
  const auto template_bound = [&](const auto& instance) {
    if (!program.is_lang_item(LangItem::Eq, interface)) {
      return SatisfiesInterface(program, type, interface);
    }
    const bool exact_met = exact();
    if (HasThreadBail()) {
      return false;
    }
    if (exact_met) {
      return true;
    }
    const Type& required = written.empty() ? type : written.front();
    const auto key = ConformanceKey(program, type);
    for (auto it =
             program.conformance_methods.lower_bound({interface, key, "", ""});
         it != program.conformance_methods.end() &&
         std::get<0>(it->first) == interface && std::get<1>(it->first) == key;
         ++it) {
      const auto* method = it->second.first;
      if (!method || method->parameters.size() != 2) {
        continue;
      }
      const bool met = SatisfiesInterface(program, type, interface,
                                          &std::get<2>(it->first));
      if (HasThreadBail()) {
        return false;
      }
      if (!met) {
        continue;
      }
      const Type& rhs = method->parameters[1].type;
      if (method->parameters[0].type == rhs) {
        if (required == type) {
          return true;
        }
        continue;
      }
      // As in project_associated, the checker or partitioner can intern a
      // nested parameterized shape while specializing its owner's arguments.
      if (rhs.element) {
        const Type substituted = substitute_type_params(
            program, instance.instance_of->generics, instance.instance_args,
            *rhs.element);
        if (HasThreadBail()) {
          return false;
        }
        if (substituted == required) {
          return true;
        }
      }
    }
    return false;
  };
  if (auto s = program.structures->find(type.name);
      s != program.structures->end() && s->second->instance_of) {
    return template_bound(*s->second);
  }
  if (auto e = program.enumerations->find(type.name);
      e != program.enumerations->end() && e->second->instance_of) {
    return template_bound(*e->second);
  }
  return exact();
}
std::string bound_arguments_text(const Interface& interface,
                                 const std::vector<Type>& written,
                                 const Type& self) {
  std::string text;
  for (size_t i = 0; i < interface.generics.size(); ++i) {
    if (i < written.size()) {
      text += display_type(written[i]);
    } else if (const auto& d = interface.generics[i].default_type;
               d && d->form == Type::Named && d->name == "Self" && !d->args) {
      text += display_type(self);
    } else if (d) {
      text += display_type(*d);
    }
    text += ',';
  }
  return text;
}
// A bound's display name with its written args (`Mul<f32>`).
std::string BoundDisplay(const Program& program, const Interface* interface,
                         const std::vector<Type>& written) {
  std::string out = interface->name;
  for (size_t i = 0; i < written.size(); ++i) {
    out += (i ? ", " : "<") + display_diagnostic_type(program, written[i]);
  }
  return written.empty() ? out : out + '>';
}
// D740: E0420 when a concrete `argument` meets bound j of `p` (an operator
// interface with `Output`) through a conformance whose Output is not the
// argument itself.
void CheckOutputIsSelf(Program& program, const GenericParam& p, size_t j,
                       const Type& argument, const std::string& where,
                       Source& source, Span span) {
  const auto* interface = p.interfaces[j].second;
  if (!OutputIsSelf(program, interface) || argument.form == Type::Parameter) {
    return;
  }
  GenericParam one = p;
  one.interfaces = {p.interfaces[j]};
  one.interface_args.clear();
  if (j < p.interface_args.size()) {
    one.interface_args.push_back(p.interface_args[j]);
  }
  const auto written =
      one.interface_args.empty() ? std::vector<Type>{} : one.interface_args[0];
  const auto output = project_associated(program, one, argument,
                                         projection_type(p.type, "Output"));
  if (HasThreadBail()) {
    return;
  }
  if (output.form == Type::Parameter || output == argument) {
    return;
  }
  RecordThreadStop(
      source, "E0420",
      "type " + display_diagnostic_type(program, argument) +
          " cannot stand for '" + p.name + "' in " + where + ": its " +
          BoundDisplay(program, interface, written) + ".Output is " +
          display_diagnostic_type(program, output) + ", but the bound `" +
          p.name + ": ops::" + BoundDisplay(program, interface, written) +
          "` means Output = " + p.name +
          " in the generic body; use a type whose Output is itself",
      span);
}

}  // namespace Agni
