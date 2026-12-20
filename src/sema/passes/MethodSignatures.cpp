#include "sema/passes/MethodSignatures.hpp"

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capability_graph.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/owner.h"
#include "sema/types/resolve.h"
#include "source/SourceFile.hpp"

namespace Agni
{

auto ResolveDestructor(Program& program, Unit& unit, Function& f) -> SemaBailKind
{
    const auto key = unit.module.name + '.' + f.destructor_target;
    auto found = program.structures->find(key);
    // c5 slice 7 (D486): an enum (generic or not) takes a destructor too.
    Enumeration* enumeration = nullptr;
    if (found == program.structures->end())
    {
        if (auto e = program.enumerations->find(key); e != program.enumerations->end())
        {
            enumeration = e->second;
        }
    }
    if (f.destructor_target.find('.') != std::string::npos || (found == program.structures->end() && !enumeration))
    {
        return FailNonThrowing(*unit.source, "E0111",
                               "destructors must name a struct or enum in their "
                               "defining module",
                               f.span);
    }
    const auto& type = enumeration ? enumeration->type : found->second->type;
    // c5 slice 5: a generic struct's destructor takes the parametric
    // `&mut Holder<T>` (its own params, in order; `Self` spells it).
    const auto receiver_matches = [&](const Type& t)
    {
        if (t == type)
        {
            return true;
        }
        const auto& generics = enumeration ? enumeration->generics : found->second->generics;
        const std::vector<Type>* instance_args = nullptr;
        if (enumeration)
        {
            const auto e = program.enumerations->find(t.name);
            if (e != program.enumerations->end() && e->second->instance_of == enumeration)
            {
                instance_args = &e->second->instance_args;
            }
        }
        else if (const auto s = program.structures->find(t.name);
                 s != program.structures->end() && s->second->instance_of == found->second)
        {
            instance_args = &s->second->instance_args;
        }
        if (generics.empty() || !instance_args)
        {
            return false;
        }
        const auto& args = *instance_args;
        for (size_t i = 0; i < args.size(); ++i)
        {
            if (args[i].form != Type::Parameter || args[i].name != generics[i].name)
            {
                return false;
            }
        }
        return args.size() == generics.size();
    };
    if (f.parameters.size() != 1 || f.parameters[0].name != "self" || f.parameters[0].mutable_binding ||
        f.parameters[0].type.form != Type::MutableReference || !receiver_matches(*f.parameters[0].type.element))
    {
        return FailNonThrowing(*unit.source, "E0102",
                               "a destructor requires exactly self: &mut " + f.destructor_target, f.span);
    }
    if (enumeration)
    {
        if (enumeration->has_backing_int())
        {
            return FailNonThrowing(*unit.source, "E0102",
                                   "integer-backed enum '" + enumeration->name + "' cannot have a destructor", f.span);
        }
        enumeration->destructor = &f;
    }
    else
    {
        if (found->second->c_layout)
        {
            return FailNonThrowing(*unit.source, "E0609",
                                   std::string(found->second->c_union ? "a c union" : "a c struct") +
                                       " has no custom destructor (C "
                                       "frees it as plain bytes)",
                                   f.span);
        }
        found->second->destructor = &f;
    }
    type.traits->destructor = true;
    return SemaBailKind::None;
}
auto ResolveMethod(Program& program, Unit& unit, Function& f) -> SemaBailKind
{
    auto dot = f.conformance_statement ? f.name.rfind('.') : f.name.find('.');
    if (dot != std::string::npos && !f.default_body_template)
    {
        auto owner = f.name.substr(0, dot), method = f.name.substr(dot + 1);
        auto found_it = program.structures->find(unit.module.name + '.' + owner);
        Structure* structure = found_it != program.structures->end() ? found_it->second : nullptr;
        // c5 slice 4: inherent methods on an enum (generic or not) in its module.
        const Enumeration* enumeration = nullptr;
        static const std::vector<Field> no_fields;
        if (!f.conformance_statement && !structure)
        {
            if (auto e = program.enumerations->find(unit.module.name + '.' + owner); e != program.enumerations->end())
            {
                enumeration = e->second;
            }
        }
        const SealedOwner sealed = f.conformance_statement || f.conformance_qualifier || structure || enumeration ||
                                           method.find('.') != std::string::npos
                                       ? SealedOwner::kNone
                                       : ClassifySealedOwner(program, unit, owner);
        if (sealed != SealedOwner::kNone)
        {
            // R5c.1 (D-R5c.10): sealed std methods on built-in types, only
            // from shipped std; the built-in accessors are not redefinable.
            if (!unit.shipped_std)
            {
                std::string message = "methods on the built-in type ";
                message += owner;
                message += " are sealed (only std defines them); write a free "
                           "function `fn ";
                message += method;
                message += "(..)` instead";
                return FailNonThrowing(*unit.source, "E0415", message, f.span);
            }
            // The receiver is `self`'s type (references stripped): `T[]` for a
            // view owner, the scalar itself otherwise.
            Type receiver{owner};
            if (!f.parameters.empty() && f.parameters[0].name == "self")
            {
                receiver = f.parameters[0].type;
            }
            while (receiver.reference())
            {
                receiver = *receiver.element;
            }
            const bool fits = sealed == SealedOwner::kView
                                  ? receiver.form == Type::Array && receiver.length == Type::unsized
                              : sealed == SealedOwner::kOptional   ? receiver.form == Type::Optional
                              : sealed == SealedOwner::kResult     ? receiver.form == Type::Result
                              : unit.builtin_types.contains(owner) ? receiver.string_view()
                                                                   : receiver == Type{owner};
            if (!fits)
            {
                std::string message = "a sealed method takes self: Self (the "
                                      "built-in ";
                message += owner;
                message += ')';
                return FailNonThrowing(*unit.source, "E0102", message, f.span);
            }
            static const std::set<std::string> view_builtins{"len", "slice", "as_ptr", "as_mut_ptr"};
            if (sealed == SealedOwner::kView && view_builtins.contains(method))
            {
                std::string message = "'";
                message += method;
                message += "' is a built-in method of ";
                message += owner;
                message += " and cannot be redefined";
                return FailNonThrowing(*unit.source, "E0101", message, f.span);
            }
            f.method_type = receiver;
            f.sealed_builtin = true;
            if (unit.shipped_std)
            {
                auto& index = program.sealed_methods[method];
                if (std::ranges::find(index, &f) == index.end())
                {
                    index.push_back(&f);
                }
            }
        }
        else if (f.conformance_statement)
        {
            auto target = ResolveStatementMethodTypeNonThrowing(program, unit, f, method);
            if (!target)
            {
                return target.error();
            }
            if (*target)
            {
                f.method_type = **target;
            }
            else
            {
                auto reg = RegisterStatementMethodNonThrowing(program, unit, f, owner, method);
                if (!reg)
                {
                    return reg.error();
                }
                structure = *reg;
            }
        }
        else if (method.find('.') != std::string::npos || (!structure && !enumeration))
        {
            if (f.conformance_qualifier)
            {
                // IS1 A6 slice 3 (D721): no statement of the target reads
                // like the qualifier.
                return FailNonThrowing(*unit.source, "E0413",
                                       "'" + qualified_member_name(f) +
                                           "' is not a requirement of a conformance of " + owner +
                                           " (qualifier names no conformance statement here)",
                                       f.span);
            }
            return FailNonThrowing(*unit.source, "E0111",
                                   "methods must be defined on a type in its defining module", f.span);
        }
        if (!f.method_type)
        {
            f.method_type = enumeration ? enumeration->type : structure->type;
            if (f.owner_generics)
            {
                // D476: the receiver type is the parametric `Pair<A, B>`.
                Type shape{owner};
                auto args = std::make_shared<std::vector<TypeArgument>>();
                for (size_t i = 0; i < f.owner_generics; ++i)
                {
                    args->push_back(TypeArgument{Type{f.generics[i].name}, nullptr, f.span});
                }
                shape.args = std::move(args);
                f.method_type = ResolveType(program, unit, shape, f.span);
                if (HasThreadBail())
                {
                    return CurrentThreadBail();
                }
            }
            for (const auto& field : enumeration ? no_fields : structure->fields)
            {
                if (field.name == method)
                {
                    return FailNonThrowing(*unit.source, "E0101", "field and method names cannot collide", f.span);
                }
            }
        }
        f.receiver = !f.parameters.empty() && f.parameters[0].name == "self";
        if (f.receiver)
        {
            auto type = f.parameters[0].type;
            if (type.reference() || type.form == Type::Owner)
            {
                type = *type.element;
            }
            if (type != *f.method_type)
            {
                return FailNonThrowing(*unit.source, "E0102", "self must be the defining type or a reference to it",
                                       f.parameters[0].span);
            }
            // A by-value method can end a declared linear root or one
            // inherited from a linear argument. Field duties remain.
            const auto& self_type = f.parameters[0].type;
            // Signatures precede the trait fixpoint. Read the resolved
            // owner arguments, including any narrowed method bounds.
            bool linear_root = false;
            if (structure && f.owner_generics && self_type.form == Type::Named)
            {
                const auto found = program.structures->find(self_type.name);
                if (found != program.structures->end() && found->second->instance_of == structure)
                {
                    linear_root = instance_linear_root(*found->second, false);
                }
            }
            f.linear_consumer = !enumeration && structure && (structure->linear || linear_root) &&
                                structure->module_name == unit.module.name && !self_type.reference() &&
                                self_type.form != Type::Owner;
            if (f.linear_consumer)
            {
                auto& consumers = structure->linear_consumers;
                if (std::ranges::find(consumers, f.name) == consumers.end())
                {
                    consumers.push_back(f.name);
                }
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
