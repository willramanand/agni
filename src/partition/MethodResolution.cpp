#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/DataLayout.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Program.hpp"
#include "model/StorageLayout.hpp"
#include "model/Type.hpp"
#include "model/TypeEncoding.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "partition/Instantiator.hpp"
#include "partition/Partition.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/InstanceTypes.hpp"
#include "sema/ReceiverView.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/Span.hpp"

namespace Agni {

std::shared_ptr<InstanceCall> Instantiator::TemplateMethod(
    const Expr& e, const Type& receiver) const {
  Type type = receiver;
  while (type.Reference() || type.m_Form == Type::Form::Owner) {
    type = *type.m_Element;
  }
  std::string module_name, qualified, key;
  const std::vector<Type>* args = nullptr;
  std::vector<Type> opt_args;
  if (type.m_Form == Type::Form::Optional && type.m_Element) {
    key = "Option";
    opt_args.push_back(*type.m_Element);
    args = &opt_args;
  } else if (type.m_Form == Type::Form::Result && type.m_Element && type.m_Error) {
    key = "Result";
    opt_args.push_back(*type.m_Element);
    opt_args.push_back(*type.m_Error);
    args = &opt_args;
  } else if (const Structure* s = FindStructure(type.m_Name);
             s && s->m_InstanceOf) {
    // R9 s5: a generic async fn's operation instance polls through its
    // template's poll (no declared `fn run$op.poll` to find), instantiated with
    // the instance's args.
    if (const Function* body = s->m_InstanceOf->m_AsyncFn;
        body && body->m_AsyncPoll && e.m_Text == "poll") {
      auto call = std::make_shared<InstanceCall>();
      call->m_Generic = body->m_AsyncPoll;
      call->m_Args = s->m_InstanceArgs;
      return call;
    }
    module_name = s->m_InstanceOf->m_ModuleName;
    qualified = s->m_InstanceOf->m_Name + '.' + e.m_Text;
    key = s->m_InstanceOf->m_Type.m_Name.Str();
    args = &s->m_InstanceArgs;
  } else if (const Enumeration* en = FindEnumeration(type.m_Name);
             en && en->m_InstanceOf) {
    module_name = en->m_InstanceOf->m_ModuleName;
    qualified = en->m_InstanceOf->m_Name + '.' + e.m_Text;
    key = en->m_InstanceOf->m_Type.m_Name.Str();
    args = &en->m_InstanceArgs;
  } else {
    return nullptr;
  }
  if (e.m_BoundInterface && !key.empty()) {
    auto met =
        program_.m_ConformanceMethods.find({e.m_BoundInterface, key, "", e.m_Text});
    if (met == program_.m_ConformanceMethods.end() &&
        !e.m_BoundInterface->m_Generics.empty()) {
      static const std::vector<Type> kNone;
      met = program_.m_ConformanceMethods.find(
          {e.m_BoundInterface, key,
           BoundArgumentsText(*e.m_BoundInterface,
                                e.m_BoundArguments ? *e.m_BoundArguments : kNone,
                                type),
           e.m_Text});
    }
    if (met != program_.m_ConformanceMethods.end() && met->second.first) {
      const Function* f = met->second.first;
      if (f->m_OwnerGenerics == f->m_Generics.size() &&
          f->m_OwnerGenerics == args->size()) {
        auto call = std::make_shared<InstanceCall>();
        call->m_Generic = f;
        call->m_Args = *args;
        return call;
      }
    }
  }
  if (module_name.empty()) {
    return nullptr;
  }
  for (const auto& unit : program_.m_Units) {
    if (unit->m_Module.m_Name != module_name) {
      continue;
    }
    for (const auto& f : unit->m_Module.m_Functions) {
      if (f.m_Name == qualified && f.m_OwnerGenerics == f.m_Generics.size() &&
          f.m_OwnerGenerics == args->size()) {
        auto call = std::make_shared<InstanceCall>();
        call->m_Generic = &f;
        call->m_Args = *args;
        return call;
      }
    }
    for (const auto& fp : unit->m_Module.m_SynthesizedMethods) {
      const auto& f = *fp;
      if (f.m_Name == qualified && f.m_OwnerGenerics == f.m_Generics.size() &&
          f.m_OwnerGenerics == args->size()) {
        auto call = std::make_shared<InstanceCall>();
        call->m_Generic = &f;
        call->m_Args = *args;
        return call;
      }
    }
  }
  return nullptr;
}

void Instantiator::AssociatedConstant(Expr& c) const {
  const auto dot = c.m_Text.find('.');
  Type parameter{c.m_Text.substr(0, dot)};
  parameter.m_Form = Type::Form::Parameter;
  const Type self = Substitute(parameter);
  std::string key = self.m_Name.Str();
  if (const Structure* s = FindStructure(self.m_Name); s && s->m_InstanceOf) {
    key = s->m_InstanceOf->m_Type.m_Name.Str();
  } else if (const Enumeration* en = FindEnumeration(self.m_Name);
             en && en->m_InstanceOf) {
    key = en->m_InstanceOf->m_Type.m_Name.Str();
  }
  const auto table = program_.m_AssociatedConsts.find({c.m_BoundInterface, key});
  const auto name = c.m_Text.substr(dot + 1);
  const auto given = table == program_.m_AssociatedConsts.end() ? nullptr
                     : table->second.contains(name) ? table->second.at(name)
                                                    : nullptr;
  if (!given) {
    Fail(current_unit_, "E0412",
         "no associated constant '" + name + "' of " +
             DisplayDiagnosticType(program_, self) +
             " found for this generic instance",
         c.m_Span);
    return;
  }
  c.m_LinkName = given->m_LinkName;
  c.m_Symbol = -1;
  c.m_Constant = given->m_Expr->m_Constant;
  c.m_FloatingConstant = given->m_Expr->m_FloatingConstant;
  c.m_BoundInterface = nullptr;
}

std::string Instantiator::ConcreteMethod(const Expr& e,
                                         const Type& receiver) const {
  Type type = receiver;
  while (type.Reference() || type.m_Form == Type::Form::Owner) {
    type = *type.m_Element;
  }
  // IS1 A6 slice 2: the method meeting the bound's requirement for this
  // conformance (bounds never name a generic interface, so the args text is
  // empty); this reaches a qualified member `fn T.I.m`, which no `T.m` link
  // name would. A generic instance's conformance is keyed by its template
  // (D479, checker conformance_key).
  if (e.m_BoundInterface) {
    std::string key = type.m_Name.Str();
    if (type.m_Form == Type::Form::Optional) {
      key = "Option";
    } else if (type.m_Form == Type::Form::Result) {
      key = "Result";
    } else if (const Structure* s = FindStructure(type.m_Name);
               s && s->m_InstanceOf) {
      key = s->m_InstanceOf->m_Type.m_Name.Str();
    } else if (const Enumeration* en = FindEnumeration(type.m_Name);
               en && en->m_InstanceOf) {
      key = en->m_InstanceOf->m_Type.m_Name.Str();
    }
    auto met =
        program_.m_ConformanceMethods.find({e.m_BoundInterface, key, "", e.m_Text});
    if (met == program_.m_ConformanceMethods.end() &&
        !e.m_BoundInterface->m_Generics.empty()) {
      static const std::vector<Type> kNone;
      met = program_.m_ConformanceMethods.find(
          {e.m_BoundInterface, key,
           BoundArgumentsText(*e.m_BoundInterface,
                                e.m_BoundArguments ? *e.m_BoundArguments : kNone,
                                type),
           e.m_Text});
    }
    if (met != program_.m_ConformanceMethods.end() && met->second.first &&
        result_.functions.contains(met->second.first->m_LinkName)) {
      return met->second.first->m_LinkName;
    }
  }
  const Structure* structure = FindStructure(type.m_Name);
  if (!structure) {
    return ImplMethod(e, type);
  }
  // An impl written in the interface's module (foreign type, c2 slice 2) links
  // under that module; otherwise the method lives in the type's own module
  // (inherent or impl).
  std::string link;
  const auto* methods = structure->m_InterfaceMethods.get();
  if (methods && methods->contains(e.m_Text)) {
    link = methods->at(e.m_Text).first->m_LinkName;
  } else {
    link = "crux_fn_" + structure->m_ModuleName + '$' + structure->m_Name + '.' +
           e.m_Text;
  }
  if (!result_.functions.contains(link)) {
    Fail(current_unit_, "E0901",
         "no method '" + e.m_Text + "' of " +
             DisplayDiagnosticType(program_, type) +
             " found for a bound call in a generic instance",
         e.m_Span);
    return {};
  }
  return link;
}

void Instantiator::DynVtable(Expr& c) {
  if (c.m_LinkName.Empty()) {
    const Interface& interface = *c.m_DynInterface;
    const Type type = *c.m_Args[0]->m_Type.m_Element;
    auto calls =
        std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
    bool any = false;
    for (size_t i = 0; i < c.m_FieldNames.size(); ++i) {
      calls->emplace_back();
      if (c.m_FieldNames[i].empty()) {
        continue;
      }
      Expr probe;
      probe.m_Span = c.m_Span;
      probe.m_Text = interface.m_Requirements[i].m_Name;
      probe.m_BoundInterface = &interface;
      if (auto call = TemplateMethod(probe, type)) {
        c.m_FieldNames[i] =
            InstanceLinkName(call->m_Generic->m_LinkName, call->m_Args);
        calls->back() = std::move(call);
        any = true;
      } else {
        c.m_FieldNames[i] = ConcreteMethod(probe, type);
        NoteCallee(c.m_FieldNames[i]);
      }
    }
    c.m_LinkName = "crux_vt$" + type.m_Name.Str() + '$' + interface.m_ModuleName +
                  '.' + interface.m_Name;
    if (any) {
      c.m_DynSlotCalls = std::move(calls);
    }
  }
  if (c.m_DynSlotCalls) {
    for (const auto& call : *c.m_DynSlotCalls) {
      if (call) {
        QueueCallee(call, c.m_Span);
      }
    }
  }
}

std::string Instantiator::ImplMethod(const Expr& e, const Type& type) const {
  // Only a named leaf (enum / primitive) has impl methods: arrays, references
  // and pointers fail at once instead of scanning every unit.
  if (type.m_Form != Type::Form::Named) {
    Fail(current_unit_, "E0901",
         "no method '" + e.m_Text + "' of " +
             DisplayDiagnosticType(program_, type) +
             " found for a bound call in a generic instance",
         e.m_Span);
    return {};
  }
  const std::string& name = type.m_Name;
  const auto dot = name.rfind('.');
  // The impl's link keeps the target as written: bare in the type's own module,
  // qualified
  // (`col.Color`) in the interface's module.
  std::vector<std::string> suffixes{'$' + name + '.' + e.m_Text};
  if (dot != std::string::npos) {
    suffixes.push_back('$' + name.substr(dot + 1) + '.' + e.m_Text);
  }
  std::string found;
  for (const auto& unit : program_.m_Units) {
    for (const auto& suffix : suffixes) {
      const auto link = "crux_fn_" + unit->m_Module.m_Name + suffix;
      const auto f = result_.functions.find(link);
      if (f == result_.functions.end() || f->second->m_Parameters.empty()) {
        continue;
      }
      Type receiver = f->second->m_Parameters[0].m_Type;
      while (receiver.Reference()) {
        receiver = *receiver.m_Element;
      }
      if (receiver == type) {
        found = link;
        break;
      }
    }
    if (!found.empty()) {
      break;
    }
  }
  if (found.empty()) {
    Fail(current_unit_, "E0901",
         "no method '" + e.m_Text + "' of " +
             DisplayDiagnosticType(program_, type) +
             " found for a bound call in a generic instance",
         e.m_Span);
    return {};
  }
  return found;
}

}  // namespace Agni
