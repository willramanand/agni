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

namespace Agni
{

auto Instantiator::TemplateMethod(const Expr& e, const Type& receiver) const -> std::shared_ptr<InstanceCall>
{
    Type type = receiver;
    while ((type.Reference() && !(type.Slice() && type.m_Form == Type::Form::SharedReference)) ||
           type.m_Form == Type::Form::Owner)
    {
        type = *type.m_Element;
    }
    std::vector<Type> methodArgs;
    if (e.m_TypeArgs && !e.m_TypeArgsOnType)
    {
        methodArgs.reserve(e.m_TypeArgs->size());
        for (const auto& arg : *e.m_TypeArgs)
        {
            methodArgs.push_back(arg.m_Type);
        }
    }
    const auto k_MakeCall = [&](const Function* f, const std::vector<Type>* ownerArgs) -> std::shared_ptr<InstanceCall>
    {
        if (!f)
        {
            return nullptr;
        }
        const size_t k_OwnerCount = ownerArgs ? ownerArgs->size() : 0;
        if (f->m_OwnerGenerics != k_OwnerCount || f->m_Generics.size() != k_OwnerCount + methodArgs.size())
        {
            return nullptr;
        }
        if (k_OwnerCount == 0 && methodArgs.empty())
        {
            return nullptr;
        }
        auto call = std::make_shared<InstanceCall>();
        call->m_Generic = f;
        call->m_Args.reserve(k_OwnerCount + methodArgs.size());
        if (ownerArgs)
        {
            call->m_Args.insert(call->m_Args.end(), ownerArgs->begin(), ownerArgs->end());
        }
        call->m_Args.insert(call->m_Args.end(), methodArgs.begin(), methodArgs.end());
        return call;
    };
    std::string moduleName;
    std::string qualified;
    std::string key;
    const std::vector<Type>* args = nullptr;
    std::vector<Type> optArgs;
    if (type.m_Form == Type::Form::Optional && type.m_Element)
    {
        key = "Option";
        optArgs.push_back(*type.m_Element);
        args = &optArgs;
    }
    else if (type.m_Form == Type::Form::Result && type.m_Element && type.m_Error)
    {
        key = "Result";
        optArgs.push_back(*type.m_Element);
        optArgs.push_back(*type.m_Error);
        args = &optArgs;
    }
    else if (type.Slice() && type.m_Form == Type::Form::SharedReference && type.m_Element && type.m_Element->m_Element)
    {
        key = "Slice";
        optArgs.push_back(*type.m_Element->m_Element);
        args = &optArgs;
    }
    else if (const Structure* s = FindStructure(type.m_Name); s && s->m_InstanceOf)
    {
        // R9 s5: a generic async fn's operation instance polls through its
        // template's poll (no declared `fn run$op.poll` to find), instantiated with
        // the instance's args.
        if (const Function* body = s->m_InstanceOf->m_AsyncFn; body && body->m_AsyncPoll && e.m_Text == "poll")
        {
            auto call = std::make_shared<InstanceCall>();
            call->m_Generic = body->m_AsyncPoll;
            call->m_Args = s->m_InstanceArgs;
            return call;
        }
        moduleName = s->m_InstanceOf->m_ModuleName;
        qualified = s->m_InstanceOf->m_Name + '.' + e.m_Text;
        key = s->m_InstanceOf->m_Type.m_Name.Str();
        args = &s->m_InstanceArgs;
    }
    else if (const Enumeration* en = FindEnumeration(type.m_Name); en && en->m_InstanceOf)
    {
        moduleName = en->m_InstanceOf->m_ModuleName;
        qualified = en->m_InstanceOf->m_Name + '.' + e.m_Text;
        key = en->m_InstanceOf->m_Type.m_Name.Str();
        args = &en->m_InstanceArgs;
    }
    else if (!methodArgs.empty())
    {
        if (const Structure* plainStruct = FindStructure(type.m_Name))
        {
            moduleName = plainStruct->m_ModuleName;
            qualified = plainStruct->m_Name + '.' + e.m_Text;
            key = plainStruct->m_Type.m_Name.Str();
        }
        else if (const Enumeration* plainEnum = FindEnumeration(type.m_Name))
        {
            moduleName = plainEnum->m_ModuleName;
            qualified = plainEnum->m_Name + '.' + e.m_Text;
            key = plainEnum->m_Type.m_Name.Str();
        }
        else if (type.m_Form == Type::Form::Named)
        {
            key = type.m_Name.Str();
        }
        else
        {
            return nullptr;
        }
    }
    else
    {
        return nullptr;
    }
    if (e.m_BoundInterface && !key.empty())
    {
        auto met = m_Program.m_ConformanceMethods.find({e.m_BoundInterface, key, "", e.m_Text});
        if (met == m_Program.m_ConformanceMethods.end() && !e.m_BoundInterface->m_Generics.empty())
        {
            static const std::vector<Type> k_None;
            met = m_Program.m_ConformanceMethods.find(
                {e.m_BoundInterface, key,
                 BoundArgumentsText(*e.m_BoundInterface, e.m_BoundArguments ? *e.m_BoundArguments : k_None, type),
                 e.m_Text});
            const bool k_SelfBoundFallback = !e.m_BoundArguments || e.m_BoundArguments->empty() ||
                                             (e.m_BoundArguments->size() == 1 && (*e.m_BoundArguments)[0] == type);
            if (met == m_Program.m_ConformanceMethods.end() && k_SelfBoundFallback)
            {
                const auto k_StripOuter = [](const Type* t) -> const Type*
                {
                    return (t->Reference() && t->m_Element && !(t->Slice() && t->m_Form == Type::Form::SharedReference))
                               ? t->m_Element.get()
                               : t;
                };
                for (auto it = m_Program.m_ConformanceMethods.lower_bound({e.m_BoundInterface, key, "", ""});
                     it != m_Program.m_ConformanceMethods.end() && std::get<0>(it->first) == e.m_BoundInterface &&
                     std::get<1>(it->first) == key;
                     ++it)
                {
                    const Function* candidate = it->second.first;
                    const size_t k_OwnerCount = args ? args->size() : 0;
                    if (std::get<3>(it->first) == e.m_Text && candidate && candidate->m_OwnerGenerics == k_OwnerCount &&
                        candidate->m_Generics.size() == k_OwnerCount + methodArgs.size() &&
                        !candidate->m_Parameters.empty())
                    {
                        const Type& methodSelf = *k_StripOuter(&candidate->m_Parameters[0].m_Type);
                        if (std::get<2>(it->first) == BoundArgumentsText(*e.m_BoundInterface, {}, methodSelf))
                        {
                            met = it;
                            break;
                        }
                    }
                }
            }
        }
        if (met != m_Program.m_ConformanceMethods.end() && met->second.first)
        {
            if (auto call = k_MakeCall(met->second.first, args))
            {
                return call;
            }
        }
    }
    if (moduleName.empty())
    {
        return nullptr;
    }
    for (const auto& unit : m_Program.m_Units)
    {
        if (unit->m_Module.m_Name != moduleName)
        {
            continue;
        }
        for (const auto& f : unit->m_Module.m_Functions)
        {
            if (f.m_Name == qualified)
            {
                if (auto call = k_MakeCall(&f, args))
                {
                    return call;
                }
            }
        }
        for (const auto& fp : unit->m_Module.m_SynthesizedMethods)
        {
            const auto& f = *fp;
            if (f.m_Name == qualified)
            {
                if (auto call = k_MakeCall(&f, args))
                {
                    return call;
                }
            }
        }
    }
    return nullptr;
}

void Instantiator::AssociatedConstant(Expr& c) const
{
    const auto k_Dot = c.m_Text.find('.');
    Type parameter{c.m_Text.substr(0, k_Dot)};
    parameter.m_Form = Type::Form::Parameter;
    const Type k_Self = Substitute(parameter);
    std::string key = k_Self.m_Name.Str();
    if (const Structure* s = FindStructure(k_Self.m_Name); s && s->m_InstanceOf)
    {
        key = s->m_InstanceOf->m_Type.m_Name.Str();
    }
    else if (const Enumeration* en = FindEnumeration(k_Self.m_Name); en && en->m_InstanceOf)
    {
        key = en->m_InstanceOf->m_Type.m_Name.Str();
    }
    const auto k_Table = m_Program.m_AssociatedConsts.find({c.m_BoundInterface, key});
    const auto k_Name = c.m_Text.substr(k_Dot + 1);
    const auto k_Given = k_Table == m_Program.m_AssociatedConsts.end() ? nullptr
                         : k_Table->second.contains(k_Name)            ? k_Table->second.at(k_Name)
                                                                       : nullptr;
    if (!k_Given)
    {
        Fail(m_CurrentUnit, "E0412",
             "no associated constant '" + k_Name + "' of " + DisplayDiagnosticType(m_Program, k_Self) +
                 " found for this generic instance",
             c.m_Span);
        return;
    }
    c.m_LinkName = k_Given->m_LinkName;
    c.m_Symbol = -1;
    c.m_Constant = k_Given->m_Expr->m_Constant;
    c.m_FloatingConstant = k_Given->m_Expr->m_FloatingConstant;
    c.m_BoundInterface = nullptr;
}

auto Instantiator::ConcreteMethod(const Expr& e, const Type& receiver) const -> std::string
{
    Type type = receiver;
    while ((type.Reference() && !(type.Slice() && type.m_Form == Type::Form::SharedReference)) ||
           type.m_Form == Type::Form::Owner)
    {
        type = *type.m_Element;
    }
    // IS1 A6 slice 2: the method meeting the bound's requirement for this
    // conformance (bounds never name a generic interface, so the args text is
    // empty); this reaches a qualified member `fn T.I.m`, which no `T.m` link
    // name would. A generic instance's conformance is keyed by its template
    // (D479, checker conformance_key).
    if (e.m_BoundInterface)
    {
        std::string key = type.m_Name.Str();
        if (type.m_Form == Type::Form::Optional)
        {
            key = "Option";
        }
        else if (type.m_Form == Type::Form::Result)
        {
            key = "Result";
        }
        else if (type.Slice() && type.m_Form == Type::Form::SharedReference)
        {
            key = "Slice";
        }
        else if (const Structure* s = FindStructure(type.m_Name); s && s->m_InstanceOf)
        {
            key = s->m_InstanceOf->m_Type.m_Name.Str();
        }
        else if (const Enumeration* en = FindEnumeration(type.m_Name); en && en->m_InstanceOf)
        {
            key = en->m_InstanceOf->m_Type.m_Name.Str();
        }
        auto met = m_Program.m_ConformanceMethods.find({e.m_BoundInterface, key, "", e.m_Text});
        if (met == m_Program.m_ConformanceMethods.end() && !e.m_BoundInterface->m_Generics.empty())
        {
            static const std::vector<Type> k_None;
            met = m_Program.m_ConformanceMethods.find(
                {e.m_BoundInterface, key,
                 BoundArgumentsText(*e.m_BoundInterface, e.m_BoundArguments ? *e.m_BoundArguments : k_None, type),
                 e.m_Text});
            const bool k_SelfBoundFallback = !e.m_BoundArguments || e.m_BoundArguments->empty() ||
                                             (e.m_BoundArguments->size() == 1 && (*e.m_BoundArguments)[0] == type);
            if (met == m_Program.m_ConformanceMethods.end() && k_SelfBoundFallback)
            {
                const auto k_StripOuter = [](const Type* t) -> const Type*
                {
                    return (t->Reference() && t->m_Element && !(t->Slice() && t->m_Form == Type::Form::SharedReference))
                               ? t->m_Element.get()
                               : t;
                };
                for (auto it = m_Program.m_ConformanceMethods.lower_bound({e.m_BoundInterface, key, "", ""});
                     it != m_Program.m_ConformanceMethods.end() && std::get<0>(it->first) == e.m_BoundInterface &&
                     std::get<1>(it->first) == key;
                     ++it)
                {
                    const Function* candidate = it->second.first;
                    if (std::get<3>(it->first) == e.m_Text && candidate &&
                        m_Result.m_Functions.contains(candidate->m_LinkName) && !candidate->m_Parameters.empty())
                    {
                        const Type& methodSelf = *k_StripOuter(&candidate->m_Parameters[0].m_Type);
                        if (std::get<2>(it->first) == BoundArgumentsText(*e.m_BoundInterface, {}, methodSelf))
                        {
                            met = it;
                            break;
                        }
                    }
                }
            }
        }
        if (met != m_Program.m_ConformanceMethods.end() && met->second.first &&
            m_Result.m_Functions.contains(met->second.first->m_LinkName))
        {
            return met->second.first->m_LinkName;
        }
    }
    const Structure* structure = FindStructure(type.m_Name);
    if (!structure)
    {
        return ImplMethod(e, type);
    }
    // An impl written in the interface's module (foreign type, c2 slice 2) links
    // under that module; otherwise the method lives in the type's own module
    // (inherent or impl).
    std::string link;
    const auto* methods = structure->m_InterfaceMethods.get();
    if (methods && methods->contains(e.m_Text))
    {
        link = methods->at(e.m_Text).first->m_LinkName;
    }
    else
    {
        link = "agni_fn_" + structure->m_ModuleName + '$' + structure->m_Name + '.' + e.m_Text;
    }
    if (!m_Result.m_Functions.contains(link))
    {
        Fail(m_CurrentUnit, "E0901",
             "no method '" + e.m_Text + "' of " + DisplayDiagnosticType(m_Program, type) +
                 " found for a bound call in a generic instance",
             e.m_Span);
        return {};
    }
    return link;
}

void Instantiator::DynVtable(Expr& c)
{
    if (c.m_LinkName.Empty())
    {
        const Interface& interface = *c.m_DynInterface;
        const Type k_Type = *c.m_Args[0]->m_Type.m_Element;
        auto calls = std::make_shared<std::vector<std::shared_ptr<const InstanceCall>>>();
        bool any = false;
        const bool k_Flattened = !interface.m_EffectiveSlots.empty();
        for (size_t i = 0; i < c.m_FieldNames.size(); ++i)
        {
            calls->emplace_back();
            if (c.m_FieldNames[i].empty())
            {
                continue;
            }
            Expr probe;
            probe.m_Span = c.m_Span;
            if (k_Flattened && i < interface.m_EffectiveSlots.size() && interface.m_EffectiveSlots[i].m_Interface)
            {
                const auto& slot = interface.m_EffectiveSlots[i];
                probe.m_Text = slot.m_Interface->m_Requirements[slot.m_RequirementIndex].m_Name;
                probe.m_BoundInterface = slot.m_Interface;
                if (!slot.m_Args.empty())
                {
                    probe.m_BoundArguments = std::make_shared<const std::vector<Type>>(slot.m_Args);
                }
            }
            else
            {
                probe.m_Text = interface.m_Requirements[i].m_Name;
                probe.m_BoundInterface = &interface;
            }
            if (auto call = TemplateMethod(probe, k_Type))
            {
                c.m_FieldNames[i] = InstanceLinkName(call->m_Generic->m_LinkName, call->m_Args);
                calls->back() = std::move(call);
                any = true;
            }
            else
            {
                c.m_FieldNames[i] = ConcreteMethod(probe, k_Type);
                NoteCallee(c.m_FieldNames[i]);
            }
        }
        c.m_LinkName = "agni_vt$" + k_Type.m_Name.Str() + '$' + interface.m_ModuleName + '.' + interface.m_Name;
        if (any)
        {
            c.m_DynSlotCalls = std::move(calls);
        }
    }
    if (c.m_DynSlotCalls)
    {
        for (const auto& call : *c.m_DynSlotCalls)
        {
            if (call)
            {
                QueueCallee(call, c.m_Span);
            }
        }
    }
}

auto Instantiator::ImplMethod(const Expr& e, const Type& type) const -> std::string
{
    // Only a named leaf (enum / primitive) has impl methods: arrays, references
    // and pointers fail at once instead of scanning every unit.
    if (type.m_Form != Type::Form::Named)
    {
        Fail(m_CurrentUnit, "E0901",
             "no method '" + e.m_Text + "' of " + DisplayDiagnosticType(m_Program, type) +
                 " found for a bound call in a generic instance",
             e.m_Span);
        return {};
    }
    const std::string& name = type.m_Name;
    const auto k_Dot = name.rfind('.');
    // The impl's link keeps the target as written: bare in the type's own module,
    // qualified
    // (`col.Color`) in the interface's module.
    std::vector<std::string> suffixes{'$' + name + '.' + e.m_Text};
    if (k_Dot != std::string::npos)
    {
        suffixes.push_back('$' + name.substr(k_Dot + 1) + '.' + e.m_Text);
    }
    std::string found;
    for (const auto& unit : m_Program.m_Units)
    {
        for (const auto& suffix : suffixes)
        {
            const auto k_Link = "agni_fn_" + unit->m_Module.m_Name + suffix;
            const auto k_F = m_Result.m_Functions.find(k_Link);
            if (k_F == m_Result.m_Functions.end() || k_F->second->m_Parameters.empty())
            {
                continue;
            }
            Type receiver = k_F->second->m_Parameters[0].m_Type;
            while (receiver.Reference())
            {
                receiver = *receiver.m_Element;
            }
            if (receiver == type)
            {
                found = k_Link;
                break;
            }
        }
        if (!found.empty())
        {
            break;
        }
    }
    if (found.empty())
    {
        Fail(m_CurrentUnit, "E0901",
             "no method '" + e.m_Text + "' of " + DisplayDiagnosticType(m_Program, type) +
                 " found for a bound call in a generic instance",
             e.m_Span);
        return {};
    }
    return found;
}

} // namespace Agni
