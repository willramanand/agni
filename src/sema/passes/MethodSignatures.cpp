#include "sema/passes/MethodSignatures.hpp"

#include <algorithm>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "CapabilityGraph.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/ReceiverKind.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/Owner.hpp"
#include "sema/types/Resolve.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto ResolveDestructor(Program& program, const Unit& unit, Function& f) -> SemaBailKind
{
    const auto k_Key = unit.m_Module.m_Name + '.' + f.m_DestructorTarget;
    auto found = program.m_Structures->find(k_Key);
    // c5 slice 7 (D486): an enum (generic or not) takes a destructor too.
    Enumeration* enumeration = nullptr;
    if (found == program.m_Structures->end())
    {
        if (const auto k_E = program.m_Enumerations->find(k_Key); k_E != program.m_Enumerations->end())
        {
            enumeration = k_E->second;
        }
    }
    if (f.m_DestructorTarget.find('.') != std::string::npos || (found == program.m_Structures->end() && !enumeration))
    {
        return FailNonThrowing(*unit.m_Source, "E0111",
                               "destructors must name a struct or enum in their "
                               "defining module",
                               f.m_Span);
    }
    const auto& type = enumeration ? enumeration->m_Type : found->second->m_Type;
    // c5 slice 5: a generic struct's destructor takes the parametric
    // `&mut Holder<T>` (its own params, in order; `Self` spells it).
    const auto k_ReceiverMatches = [&](const Type& t)
    {
        if (t == type)
        {
            return true;
        }
        const auto& generics = enumeration ? enumeration->m_Generics : found->second->m_Generics;
        const std::vector<Type>* instanceArgs = nullptr;
        if (enumeration)
        {
            const auto k_E = program.m_Enumerations->find(t.m_Name);
            if (k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf == enumeration)
            {
                instanceArgs = &k_E->second->m_InstanceArgs;
            }
        }
        else if (const auto k_S = program.m_Structures->find(t.m_Name);
                 k_S != program.m_Structures->end() && k_S->second->m_InstanceOf == found->second)
        {
            instanceArgs = &k_S->second->m_InstanceArgs;
        }
        if (generics.empty() || !instanceArgs)
        {
            return false;
        }
        const auto& args = *instanceArgs;
        for (size_t i = 0; i < args.size(); ++i)
        {
            if (args[i].m_Form != Type::Form::Parameter || args[i].m_Name != generics[i].m_Name)
            {
                return false;
            }
        }
        return args.size() == generics.size();
    };
    if (f.m_Parameters.size() != 1 || !HasSelfParameter(f.m_Parameters) || f.m_Parameters[0].m_MutableBinding ||
        f.m_Parameters[0].m_Type.m_Form != Type::Form::MutableReference ||
        !k_ReceiverMatches(*f.m_Parameters[0].m_Type.m_Element))
    {
        return FailNonThrowing(*unit.m_Source, "E0102",
                               "a destructor requires exactly self: &mut " + f.m_DestructorTarget, f.m_Span);
    }
    if (enumeration)
    {
        if (enumeration->HasBackingInt())
        {
            return FailNonThrowing(*unit.m_Source, "E0102",
                                   "integer-backed enum '" + enumeration->m_Name + "' cannot have a destructor",
                                   f.m_Span);
        }
        enumeration->m_Destructor = &f;
    }
    else
    {
        if (found->second->m_CLayout)
        {
            return FailNonThrowing(*unit.m_Source, "E0609",
                                   std::string(found->second->m_CUnion ? "a c union" : "a c struct") +
                                       " has no custom destructor (C "
                                       "frees it as plain bytes)",
                                   f.m_Span);
        }
        found->second->m_Destructor = &f;
    }
    type.m_Traits->m_Destructor = true;
    return SemaBailKind::None;
}
auto ResolveMethod(Program& program, Unit& unit, Function& f) -> SemaBailKind
{
    const auto k_Dot = f.m_ConformanceStatement ? f.m_Name.rfind('.') : f.m_Name.find('.');
    if (k_Dot != std::string::npos && !f.m_DefaultBodyTemplate)
    {
        const auto k_Owner = f.m_Name.substr(0, k_Dot);
        const auto k_Method = f.m_Name.substr(k_Dot + 1);
        const auto k_FoundIt = program.m_Structures->find(unit.m_Module.m_Name + '.' + k_Owner);
        Structure* structure = k_FoundIt != program.m_Structures->end() ? k_FoundIt->second : nullptr;
        // c5 slice 4: inherent methods on an enum (generic or not) in its module.
        const Enumeration* enumeration = nullptr;
        static const std::vector<Field> k_NoFields;
        if (!f.m_ConformanceStatement && !structure)
        {
            if (const auto k_E = program.m_Enumerations->find(unit.m_Module.m_Name + '.' + k_Owner);
                k_E != program.m_Enumerations->end())
            {
                enumeration = k_E->second;
            }
        }
        const SealedOwner k_Sealed = f.m_ConformanceStatement || f.m_ConformanceQualifier || structure || enumeration ||
                                             k_Method.find('.') != std::string::npos
                                         ? SealedOwner::None
                                         : ClassifySealedOwner(program, unit, k_Owner);
        if (k_Sealed != SealedOwner::None)
        {
            // R5c.1 (D-R5c.10): sealed std methods on built-in types, only
            // from shipped std; the built-in accessors are not redefinable.
            if (!unit.m_ShippedStd)
            {
                std::string message = "methods on the built-in type ";
                message += k_Owner;
                message += " are sealed (only std defines them); write a free "
                           "function `fn ";
                message += k_Method;
                message += "(..)` instead";
                return FailNonThrowing(*unit.m_Source, "E0415", message, f.m_Span);
            }
            // The receiver is `self`'s type (references stripped): `T[]` for a
            // view owner, the scalar itself otherwise.
            Type receiver{k_Owner};
            if (!f.m_AssociatedSyntax && HasSelfParameter(f.m_Parameters))
            {
                receiver = f.m_Parameters[0].m_Type;
            }
            receiver = StripAllReceiverIndirection(std::move(receiver));
            const bool k_Fits = k_Sealed == SealedOwner::View
                                    ? receiver.m_Form == Type::Form::Array && receiver.m_Length == Type::k_Unsized
                                : k_Sealed == SealedOwner::Optional     ? receiver.m_Form == Type::Form::Optional
                                : k_Sealed == SealedOwner::Result       ? receiver.m_Form == Type::Form::Result
                                : unit.m_BuiltinTypes.contains(k_Owner) ? receiver.StringView()
                                                                        : receiver == Type{k_Owner};
            if (!k_Fits)
            {
                std::string message = "a sealed method takes self: Self (the "
                                      "built-in ";
                message += k_Owner;
                message += ')';
                return FailNonThrowing(*unit.m_Source, "E0102", message, f.m_Span);
            }
            static const std::set<std::string> k_ViewBuiltins{"len", "slice", "as_ptr", "as_mut_ptr"};
            if (k_Sealed == SealedOwner::View && k_ViewBuiltins.contains(k_Method))
            {
                std::string message = "'";
                message += k_Method;
                message += "' is a built-in method of ";
                message += k_Owner;
                message += " and cannot be redefined";
                return FailNonThrowing(*unit.m_Source, "E0101", message, f.m_Span);
            }
            f.m_MethodType = receiver;
            f.m_SealedBuiltin = true;
            if (unit.m_ShippedStd)
            {
                auto& index = program.m_SealedMethods[k_Method];
                if (std::ranges::find(index, &f) == index.end())
                {
                    index.push_back(&f);
                }
            }
        }
        else if (f.m_ConformanceStatement)
        {
            auto target = ResolveStatementMethodTypeNonThrowing(program, unit, f, k_Method);
            if (!target)
            {
                return target.error();
            }
            if (*target)
            {
                f.m_MethodType = **target;
            }
            else
            {
                auto reg = RegisterStatementMethodNonThrowing(program, unit, f, k_Owner, k_Method);
                if (!reg)
                {
                    return reg.error();
                }
                structure = *reg;
            }
        }
        else if (k_Method.find('.') != std::string::npos || (!structure && !enumeration))
        {
            if (f.m_ConformanceQualifier)
            {
                // IS1 A6 slice 3 (D721): no statement of the target reads
                // like the qualifier.
                return FailNonThrowing(*unit.m_Source, "E0413",
                                       "'" + QualifiedMemberName(f) + "' is not a requirement of a conformance of " +
                                           k_Owner + " (qualifier names no conformance statement here)",
                                       f.m_Span);
            }
            return FailNonThrowing(*unit.m_Source, "E0111", "methods must be defined on a type in its defining module",
                                   f.m_Span);
        }
        if (!f.m_MethodType)
        {
            f.m_MethodType = enumeration ? enumeration->m_Type : structure->m_Type;
            if (f.m_OwnerGenerics)
            {
                // D476: the receiver type is the parametric `Pair<A, B>`.
                Type shape{k_Owner};
                auto args = std::make_shared<std::vector<TypeArgument>>();
                for (size_t i = 0; i < f.m_OwnerGenerics; ++i)
                {
                    args->push_back(TypeArgument{Type{f.m_Generics[i].m_Name}, nullptr, f.m_Span});
                }
                shape.m_Args = std::move(args);
                f.m_MethodType = ResolveType(program, unit, shape, f.m_Span);
                if (HasThreadBail())
                {
                    return CurrentThreadBail();
                }
            }
            for (const auto& field : enumeration ? k_NoFields : structure->m_Fields)
            {
                if (field.m_Name == k_Method)
                {
                    const auto [k_Line, k_Col] = unit.m_Source->Position(field.m_Span.m_Start);
                    (void)k_Col;
                    return FailNonThrowing(*unit.m_Source, "E0101",
                                           "field and method names cannot collide: '" + field.m_Name +
                                               "' is already declared as a field on line " + std::to_string(k_Line),
                                           f.m_Span);
                }
            }
        }
        f.m_Receiver = !f.m_AssociatedSyntax && HasSelfParameter(f.m_Parameters);
        if (f.m_Receiver)
        {
            const Type k_Type = StripReceiverIndirection(f.m_Parameters[0].m_Type);
            if (k_Type != *f.m_MethodType)
            {
                return FailNonThrowing(*unit.m_Source, "E0102", "self must be the defining type or a reference to it",
                                       f.m_Parameters[0].m_Span);
            }
            // A by-value method can end a declared linear root or one
            // inherited from a linear argument. Field duties remain.
            const auto& selfType = f.m_Parameters[0].m_Type;
            // Signatures precede the trait fixpoint. Read the resolved
            // owner arguments, including any narrowed method bounds.
            bool linearRoot = false;
            if (structure && f.m_OwnerGenerics && selfType.m_Form == Type::Form::Named)
            {
                const auto k_Found = program.m_Structures->find(selfType.m_Name);
                if (k_Found != program.m_Structures->end() && k_Found->second->m_InstanceOf == structure)
                {
                    linearRoot = InstanceLinearRoot(*k_Found->second, false);
                }
            }
            f.m_LinearConsumer = !enumeration && structure && (structure->m_Linear || linearRoot) &&
                                 structure->m_ModuleName == unit.m_Module.m_Name &&
                                 IsByValueSelfParameter(f.m_Parameters);
            if (f.m_LinearConsumer)
            {
                auto& consumers = structure->m_LinearConsumers;
                if (std::ranges::find(consumers, f.m_Name) == consumers.end())
                {
                    consumers.push_back(f.m_Name);
                }
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
