#include "sema/generics/InterfaceBounds.hpp"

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
#include "sema/AssociatedTypes.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/EnumBacking.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// The nominal a conformance is recorded for: an instance's template (one impl
// covers every instance, D479), else the type itself.
std::string ConformanceKey(const Program& program, const Type& type) {
  if (type.m_Form == Type::Form::Optional) {
    return "Option";
  }
  if (type.m_Form == Type::Form::Result) {
    return "Result";
  }
  if (auto s = program.m_Structures->find(type.m_Name);
      s != program.m_Structures->end() && s->second->m_InstanceOf) {
    return s->second->m_InstanceOf->m_Type.m_Name.Str();
  }
  if (auto e = program.m_Enumerations->find(type.m_Name);
      e != program.m_Enumerations->end() && e->second->m_InstanceOf) {
    return e->second->m_InstanceOf->m_Type.m_Name.Str();
  }
  return type.m_Name.Str();
}
// c7f (D740, user 2026-11-22): a bound on a std::ops operator interface with an
// associated `Output` (Add Sub Mul Div Rem Neg, bit ops, shifts; not Index /
// IndexMut) implies `Output = T` in the generic body, so `a + b + c` chains on
// T; an instance whose conformance has another Output is E0420 at the
// instantiation site.
bool OutputIsSelf(const Program& program, const Interface* interface) {
  const auto role = program.OperatorRole(interface);
  if (role == LangItem::Count || role == LangItem::Index ||
      role == LangItem::IndexMut) {
    return false;
  }
  return std::ranges::any_of(interface->m_Types,
                             [](const auto& a) { return a.m_Name == "Output"; });
}
// R4c c7 slice 3 (spec 11 Operators, D735): the std::ops interfaces a builtin
// scalar meets through its built-in operators. Integers: Eq, Order, arithmetic,
// bit ops (Neg signed only); floats: Eq + `+ - * /` + Neg, never Order (NaN,
// spec 11) or Rem (no float `%`); bool: Eq.
bool BuiltinOperatorConformance(const Program& program, const Type& type,
                                const Interface* interface) {
  const auto role = program.OperatorRole(interface);
  if (type.m_Form != Type::Form::Named || role == LangItem::Count) {
    return false;
  }
  if (role == LangItem::Eq) {
    return type.Numeric() || type.m_Name == "bool" || type.Character() ||
           BackedEnumeration(program, type) != nullptr;
  }
  if (type.Character()) {
    return role == LangItem::Order;
  }
  if (type.Floating()) {
    return role == LangItem::Add || role == LangItem::Sub ||
           role == LangItem::Mul || role == LangItem::Div ||
           role == LangItem::Neg;
  }
  if (!type.Integer()) {
    return false;
  }
  if (role == LangItem::Neg) {
    return type.SignedInt();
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
  return type.m_Name == "Self" ||
         (type.m_Element && MentionsSelfType(*type.m_Element)) ||
         (type.m_Error && MentionsSelfType(*type.m_Error)) ||
         (type.m_Params && std::ranges::any_of(*type.m_Params, [](const Type& p) {
            return MentionsSelfType(p);
          }));
}
// SO.2 slice 2 (D938, D-B8): an interface whose every requirement only reads
// through a `self: &Self` receiver and names `Self` nowhere else (no associated
// types / consts, no generics, no static or by-value fns, no `other: &Self`).
bool ReadsThroughSharedSelf(const Interface* interface) {
  return interface && !interface->m_Requirements.empty() &&
         interface->m_Types.empty() && interface->m_Constants.empty() &&
         interface->m_Generics.empty() &&
         std::ranges::all_of(interface->m_Requirements, [](const Function& f) {
           return !f.m_Parameters.empty() && f.m_Parameters[0].m_Name == "self" &&
                  f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference &&
                  f.m_Generics.empty() && !MentionsSelfType(f.m_Result) &&
                  std::all_of(f.m_Parameters.begin() + 1, f.m_Parameters.end(),
                              [](const Parameter& p) {
                                return !MentionsSelfType(p.m_Type);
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
  if (type.Reference() && type.m_Element && type.m_Element->m_Form == Type::Form::Named &&
      ReadsThroughSharedSelf(interface)) {
    return SatisfiesInterface(program, *type.m_Element, interface);
  }
  if (type.m_Form == Type::Form::Parameter) {
    bool met = false;
    EachNamedParameter(ActiveTypeParameters(program), type.m_Name.Str(),
                       [&](const GenericParam& p) {
                         for (const auto& [_, bound] : p.m_Interfaces) {
                           met = met || bound == interface;
                         }
                       });
    return met;
  }
  if (program.m_Conformances.contains({interface, type.m_Name})) {
    return true;
  }
  const auto key = ConformanceKey(program, type);
  if (!program.m_Conformances.contains({interface, key})) {
    return false;
  }
  // R5c.1 slice 3 (D-C294): a conditional conformance holds for the instances
  // whose args meet its head's bounds.
  const auto heads = program.m_ConformanceConditions.find({interface, key});
  if (heads == program.m_ConformanceConditions.end()) {
    return true;
  }
  // A query without an operand asks whether any specialization applies. Bound
  // matching and operator dispatch select a single specialization explicitly.
  if (!specialization && !interface->m_Generics.empty()) {
    for (auto it = program.m_ConformanceHomes.lower_bound({interface, key, ""});
         it != program.m_ConformanceHomes.end() &&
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
  if (type.m_Form == Type::Form::Optional && type.m_Element) {
    opt_args.push_back(*type.m_Element);
    args = &opt_args;
  } else if (type.m_Form == Type::Form::Result && type.m_Element && type.m_Error) {
    opt_args.push_back(*type.m_Element);
    opt_args.push_back(*type.m_Error);
    args = &opt_args;
  } else if (auto s = program.m_Structures->find(type.m_Name);
             s != program.m_Structures->end()) {
    args = &s->second->m_InstanceArgs;
  } else if (auto e = program.m_Enumerations->find(type.m_Name);
             e != program.m_Enumerations->end()) {
    args = &e->second->m_InstanceArgs;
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
  if (!interface || interface->m_Generics.empty()) {
    return SatisfiesInterface(program, type, interface);
  }
  if (type.m_Form == Type::Form::Parameter) {
    bool met = false;
    EachNamedParameter(ActiveTypeParameters(program), type.m_Name.Str(),
                       [&](const GenericParam& p) {
                         for (size_t j = 0; j < p.m_Interfaces.size(); ++j) {
                           met =
                               met || (p.m_Interfaces[j].second == interface &&
                                       (j < p.m_InterfaceArgs.size()
                                            ? p.m_InterfaceArgs[j]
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
    const auto operand = BoundArgumentsText(*interface, written, type);
    return program.m_ConformanceHomes.contains(
               {interface, ConformanceKey(program, type), operand}) &&
           SatisfiesInterface(program, type, interface, &operand);
  };
  // A generic instance's conformance is keyed by its template (args may name
  // its params). Both Eq<Self> and Eq<Other<T>> need the concrete right operand
  // of this instance.
  const auto template_bound = [&](const auto& instance) {
    if (!program.IsLangItem(LangItem::Eq, interface)) {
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
             program.m_ConformanceMethods.lower_bound({interface, key, "", ""});
         it != program.m_ConformanceMethods.end() &&
         std::get<0>(it->first) == interface && std::get<1>(it->first) == key;
         ++it) {
      const auto* method = it->second.first;
      if (!method || method->m_Parameters.size() != 2) {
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
      const Type& rhs = method->m_Parameters[1].m_Type;
      if (method->m_Parameters[0].m_Type == rhs) {
        if (required == type) {
          return true;
        }
        continue;
      }
      // As in project_associated, the checker or partitioner can intern a
      // nested parameterized shape while specializing its owner's arguments.
      if (rhs.m_Element) {
        const Type substituted = substitute_type_params(
            program, instance.m_InstanceOf->m_Generics, instance.m_InstanceArgs,
            *rhs.m_Element);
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
  if (auto s = program.m_Structures->find(type.m_Name);
      s != program.m_Structures->end() && s->second->m_InstanceOf) {
    return template_bound(*s->second);
  }
  if (auto e = program.m_Enumerations->find(type.m_Name);
      e != program.m_Enumerations->end() && e->second->m_InstanceOf) {
    return template_bound(*e->second);
  }
  return exact();
}
std::string BoundArgumentsText(const Interface& interface,
                                 const std::vector<Type>& written,
                                 const Type& self) {
  std::string text;
  for (size_t i = 0; i < interface.m_Generics.size(); ++i) {
    if (i < written.size()) {
      text += DisplayType(written[i]);
    } else if (const auto& d = interface.m_Generics[i].m_DefaultType;
               d && d->m_Form == Type::Form::Named && d->m_Name == "Self" && !d->m_Args) {
      text += DisplayType(self);
    } else if (d) {
      text += DisplayType(*d);
    }
    text += ',';
  }
  return text;
}
// A bound's display name with its written args (`Mul<f32>`).
std::string BoundDisplay(const Program& program, const Interface* interface,
                         const std::vector<Type>& written) {
  std::string out = interface->m_Name;
  for (size_t i = 0; i < written.size(); ++i) {
    out += (i ? ", " : "<") + DisplayDiagnosticType(program, written[i]);
  }
  return written.empty() ? out : out + '>';
}
// D740: E0420 when a concrete `argument` meets bound j of `p` (an operator
// interface with `Output`) through a conformance whose Output is not the
// argument itself.
void CheckOutputIsSelf(Program& program, const GenericParam& p, size_t j,
                       const Type& argument, const std::string& where,
                       Source& source, Span span) {
  const auto* interface = p.m_Interfaces[j].second;
  if (!OutputIsSelf(program, interface) || argument.m_Form == Type::Form::Parameter) {
    return;
  }
  GenericParam one = p;
  one.m_Interfaces = {p.m_Interfaces[j]};
  one.m_InterfaceArgs.clear();
  if (j < p.m_InterfaceArgs.size()) {
    one.m_InterfaceArgs.push_back(p.m_InterfaceArgs[j]);
  }
  const auto written =
      one.m_InterfaceArgs.empty() ? std::vector<Type>{} : one.m_InterfaceArgs[0];
  const auto output = project_associated(program, one, argument,
                                         projection_type(p.m_Type, "Output"));
  if (HasThreadBail()) {
    return;
  }
  if (output.m_Form == Type::Form::Parameter || output == argument) {
    return;
  }
  RecordThreadStop(
      source, "E0420",
      "type " + DisplayDiagnosticType(program, argument) +
          " cannot stand for '" + p.m_Name + "' in " + where + ": its " +
          BoundDisplay(program, interface, written) + ".Output is " +
          DisplayDiagnosticType(program, output) + ", but the bound `" +
          p.m_Name + ": ops::" + BoundDisplay(program, interface, written) +
          "` means Output = " + p.m_Name +
          " in the generic body; use a type whose Output is itself",
      span);
}

}  // namespace Agni
