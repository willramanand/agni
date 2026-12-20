#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ir/data_layout.h"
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
#include "partition/instantiator.h"
#include "partition/partition.h"
#include "sema/associated_types.h"
#include "sema/instance_types.h"
#include "sema/receiver_view.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/Span.hpp"

namespace Agni {

std::shared_ptr<InstanceCall> Instantiator::TemplateMethod(
    const Expr& e, const Type& receiver) const {
  Type type = receiver;
  while (type.reference() || type.form == Type::Owner) {
    type = *type.element;
  }
  std::string module_name, qualified, key;
  const std::vector<Type>* args = nullptr;
  std::vector<Type> opt_args;
  if (type.form == Type::Optional && type.element) {
    key = "Option";
    opt_args.push_back(*type.element);
    args = &opt_args;
  } else if (type.form == Type::Result && type.element && type.error) {
    key = "Result";
    opt_args.push_back(*type.element);
    opt_args.push_back(*type.error);
    args = &opt_args;
  } else if (const Structure* s = FindStructure(type.name);
             s && s->instance_of) {
    // R9 s5: a generic async fn's operation instance polls through its
    // template's poll (no declared `fn run$op.poll` to find), instantiated with
    // the instance's args.
    if (const Function* body = s->instance_of->async_fn;
        body && body->async_poll && e.text == "poll") {
      auto call = std::make_shared<InstanceCall>();
      call->generic = body->async_poll;
      call->args = s->instance_args;
      return call;
    }
    module_name = s->instance_of->module_name;
    qualified = s->instance_of->name + '.' + e.text;
    key = s->instance_of->type.name.str();
    args = &s->instance_args;
  } else if (const Enumeration* en = FindEnumeration(type.name);
             en && en->instance_of) {
    module_name = en->instance_of->module_name;
    qualified = en->instance_of->name + '.' + e.text;
    key = en->instance_of->type.name.str();
    args = &en->instance_args;
  } else {
    return nullptr;
  }
  if (e.bound_interface && !key.empty()) {
    auto met =
        program_.conformance_methods.find({e.bound_interface, key, "", e.text});
    if (met == program_.conformance_methods.end() &&
        !e.bound_interface->generics.empty()) {
      static const std::vector<Type> kNone;
      met = program_.conformance_methods.find(
          {e.bound_interface, key,
           bound_arguments_text(*e.bound_interface,
                                e.bound_arguments ? *e.bound_arguments : kNone,
                                type),
           e.text});
    }
    if (met != program_.conformance_methods.end() && met->second.first) {
      const Function* f = met->second.first;
      if (f->owner_generics == f->generics.size() &&
          f->owner_generics == args->size()) {
        auto call = std::make_shared<InstanceCall>();
        call->generic = f;
        call->args = *args;
        return call;
      }
    }
  }
  if (module_name.empty()) {
    return nullptr;
  }
  for (const auto& unit : program_.units) {
    if (unit->module.name != module_name) {
      continue;
    }
    for (const auto& f : unit->module.functions) {
      if (f.name == qualified && f.owner_generics == f.generics.size() &&
          f.owner_generics == args->size()) {
        auto call = std::make_shared<InstanceCall>();
        call->generic = &f;
        call->args = *args;
        return call;
      }
    }
    for (const auto& fp : unit->module.synthesized_methods) {
      const auto& f = *fp;
      if (f.name == qualified && f.owner_generics == f.generics.size() &&
          f.owner_generics == args->size()) {
        auto call = std::make_shared<InstanceCall>();
        call->generic = &f;
        call->args = *args;
        return call;
      }
    }
  }
  return nullptr;
}

void Instantiator::AssociatedConstant(Expr& c) const {
  const auto dot = c.text.find('.');
  Type parameter{c.text.substr(0, dot)};
  parameter.form = Type::Parameter;
  const Type self = Substitute(parameter);
  std::string key = self.name.str();
  if (const Structure* s = FindStructure(self.name); s && s->instance_of) {
    key = s->instance_of->type.name.str();
  } else if (const Enumeration* en = FindEnumeration(self.name);
             en && en->instance_of) {
    key = en->instance_of->type.name.str();
  }
  const auto table = program_.associated_consts.find({c.bound_interface, key});
  const auto name = c.text.substr(dot + 1);
  const auto given = table == program_.associated_consts.end() ? nullptr
                     : table->second.contains(name) ? table->second.at(name)
                                                    : nullptr;
  if (!given) {
    Fail(current_unit_, "E0412",
         "no associated constant '" + name + "' of " +
             display_diagnostic_type(program_, self) +
             " found for this generic instance",
         c.span);
    return;
  }
  c.link_name = given->link_name;
  c.symbol = -1;
  c.constant = given->expr->constant;
  c.floating_constant = given->expr->floating_constant;
  c.bound_interface = nullptr;
}

std::string Instantiator::ConcreteMethod(const Expr& e,
                                         const Type& receiver) const {
  Type type = receiver;
  while (type.reference() || type.form == Type::Owner) {
    type = *type.element;
  }
  // IS1 A6 slice 2: the method meeting the bound's requirement for this
  // conformance (bounds never name a generic interface, so the args text is
  // empty); this reaches a qualified member `fn T.I.m`, which no `T.m` link
  // name would. A generic instance's conformance is keyed by its template
  // (D479, checker conformance_key).
  if (e.bound_interface) {
    std::string key = type.name.str();
    if (type.form == Type::Optional) {
      key = "Option";
    } else if (type.form == Type::Result) {
      key = "Result";
    } else if (const Structure* s = FindStructure(type.name);
               s && s->instance_of) {
      key = s->instance_of->type.name.str();
    } else if (const Enumeration* en = FindEnumeration(type.name);
               en && en->instance_of) {
      key = en->instance_of->type.name.str();
    }
    auto met =
        program_.conformance_methods.find({e.bound_interface, key, "", e.text});
    if (met == program_.conformance_methods.end() &&
        !e.bound_interface->generics.empty()) {
      static const std::vector<Type> kNone;
      met = program_.conformance_methods.find(
          {e.bound_interface, key,
           bound_arguments_text(*e.bound_interface,
                                e.bound_arguments ? *e.bound_arguments : kNone,
                                type),
           e.text});
    }
    if (met != program_.conformance_methods.end() && met->second.first &&
        result_.functions.contains(met->second.first->link_name)) {
      return met->second.first->link_name;
    }
  }
  const Structure* structure = FindStructure(type.name);
  if (!structure) {
    return ImplMethod(e, type);
  }
  // An impl written in the interface's module (foreign type, c2 slice 2) links
  // under that module; otherwise the method lives in the type's own module
  // (inherent or impl).
  std::string link;
  const auto* methods = structure->interface_methods.get();
  if (methods && methods->contains(e.text)) {
    link = methods->at(e.text).first->link_name;
  } else {
    link = "crux_fn_" + structure->module_name + '$' + structure->name + '.' +
           e.text;
  }
  if (!result_.functions.contains(link)) {
    Fail(current_unit_, "E0901",
         "no method '" + e.text + "' of " +
             display_diagnostic_type(program_, type) +
             " found for a bound call in a generic instance",
         e.span);
    return {};
  }
  return link;
}

void Instantiator::DynVtable(Expr& c) {
  if (c.link_name.Empty()) {
    const Interface& interface = *c.dyn_interface;
    const Type type = *c.args[0]->type.element;
    auto calls =
        std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
    bool any = false;
    for (size_t i = 0; i < c.field_names.size(); ++i) {
      calls->emplace_back();
      if (c.field_names[i].empty()) {
        continue;
      }
      Expr probe;
      probe.span = c.span;
      probe.text = interface.requirements[i].name;
      probe.bound_interface = &interface;
      if (auto call = TemplateMethod(probe, type)) {
        c.field_names[i] =
            instance_link_name(call->generic->link_name, call->args);
        calls->back() = std::move(call);
        any = true;
      } else {
        c.field_names[i] = ConcreteMethod(probe, type);
        NoteCallee(c.field_names[i]);
      }
    }
    c.link_name = "crux_vt$" + type.name.str() + '$' + interface.module_name +
                  '.' + interface.name;
    if (any) {
      c.dyn_slot_calls = std::move(calls);
    }
  }
  if (c.dyn_slot_calls) {
    for (const auto& call : *c.dyn_slot_calls) {
      if (call) {
        QueueCallee(call, c.span);
      }
    }
  }
}

std::string Instantiator::ImplMethod(const Expr& e, const Type& type) const {
  // Only a named leaf (enum / primitive) has impl methods: arrays, references
  // and pointers fail at once instead of scanning every unit.
  if (type.form != Type::Named) {
    Fail(current_unit_, "E0901",
         "no method '" + e.text + "' of " +
             display_diagnostic_type(program_, type) +
             " found for a bound call in a generic instance",
         e.span);
    return {};
  }
  const std::string& name = type.name;
  const auto dot = name.rfind('.');
  // The impl's link keeps the target as written: bare in the type's own module,
  // qualified
  // (`col.Color`) in the interface's module.
  std::vector<std::string> suffixes{'$' + name + '.' + e.text};
  if (dot != std::string::npos) {
    suffixes.push_back('$' + name.substr(dot + 1) + '.' + e.text);
  }
  std::string found;
  for (const auto& unit : program_.units) {
    for (const auto& suffix : suffixes) {
      const auto link = "crux_fn_" + unit->module.name + suffix;
      const auto f = result_.functions.find(link);
      if (f == result_.functions.end() || f->second->parameters.empty()) {
        continue;
      }
      Type receiver = f->second->parameters[0].type;
      while (receiver.reference()) {
        receiver = *receiver.element;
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
         "no method '" + e.text + "' of " +
             display_diagnostic_type(program_, type) +
             " found for a bound call in a generic instance",
         e.span);
    return {};
  }
  return found;
}

}  // namespace Agni
