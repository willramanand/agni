#include "sema/generics/InterfaceBounds.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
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
#include "sema/InstanceTypes.hpp"
#include "sema/Substitution.hpp"
#include "sema/types/EnumBacking.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// The nominal a conformance is recorded for: an instance's template (one impl
// covers every instance, D479), else the type itself.
auto ConformanceKey(const Program& program, const Type& type) -> std::string
{
    if (type.m_Form == Type::Form::Optional)
    {
        return "Option";
    }
    if (type.m_Form == Type::Form::Result)
    {
        return "Result";
    }
    if (type.Slice() && type.m_Form == Type::Form::SharedReference)
    {
        return "Slice";
    }
    if (const auto k_S = program.m_Structures->find(type.m_Name);
        k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
    {
        return k_S->second->m_InstanceOf->m_Type.m_Name.Str();
    }
    if (const auto k_E = program.m_Enumerations->find(type.m_Name);
        k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
    {
        return k_E->second->m_InstanceOf->m_Type.m_Name.Str();
    }
    return type.m_Name.Str();
}
// c7f (D740, user 2026-11-22): a bound on a std::ops operator interface with an
// associated `Output` (Add Sub Mul Div Rem Neg, bit ops, shifts; not Index /
// IndexMut) implies `Output = T` in the generic body, so `a + b + c` chains on
// T; an instance whose conformance has another Output is E0420 at the
// instantiation site.
auto OutputIsSelf(const Program& program, const Interface* interface) -> bool
{
    const auto k_Role = program.OperatorRole(interface);
    if (k_Role == LangItem::Count || k_Role == LangItem::Index || k_Role == LangItem::IndexMut)
    {
        return false;
    }
    return std::ranges::any_of(interface->m_Types,
                               [](const auto& a)
                               {
                                   return a.m_Name == "Output";
                               });
}
// R4c c7 slice 3 (spec 11 Operators, D735): the std::ops interfaces a builtin
// scalar meets through its built-in operators. Integers: Eq, Order, arithmetic,
// bit ops (Neg signed only); floats: Eq + `+ - * /` + Neg, never Order (NaN,
// spec 11) or Rem (no float `%`); bool: Eq.
auto BuiltinOperatorConformance(const Program& program, const Type& type, const Interface* interface) -> bool
{
    const auto k_Role = program.OperatorRole(interface);
    if (type.m_Form != Type::Form::Named || k_Role == LangItem::Count)
    {
        return false;
    }
    if (k_Role == LangItem::Eq)
    {
        return type.Numeric() || type.m_Name == "bool" || type.Character() ||
               BackedEnumeration(program, type) != nullptr;
    }
    if (type.Character())
    {
        return k_Role == LangItem::Order;
    }
    if (type.Floating())
    {
        return k_Role == LangItem::Add || k_Role == LangItem::Sub || k_Role == LangItem::Mul ||
               k_Role == LangItem::Div || k_Role == LangItem::Neg;
    }
    if (!type.Integer())
    {
        return false;
    }
    if (k_Role == LangItem::Neg)
    {
        return type.SignedInt();
    }
    return k_Role == LangItem::Order || k_Role == LangItem::Add || k_Role == LangItem::Sub || k_Role == LangItem::Mul ||
           k_Role == LangItem::Div || k_Role == LangItem::Rem || k_Role == LangItem::BitAnd ||
           k_Role == LangItem::BitOr || k_Role == LangItem::BitXor || k_Role == LangItem::Shl ||
           k_Role == LangItem::Shr || k_Role == LangItem::BitNot;
}
namespace
{
constexpr size_t k_MaxParentExpansionDepth = 32;

auto TypeMentionsSelfInner(const Program& program, const Type& t, std::vector<TypeName>& visited) -> bool
{
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) &&
        (t.m_Name == "Self" || t.m_Name.StartsWith("Self.")) && !t.m_Args)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args && std::ranges::any_of(*t.m_Args,
                                            [&](const TypeArgument& a)
                                            {
                                                return TypeMentionsSelfInner(program, a.m_Type, visited);
                                            }))
        {
            return true;
        }
        if (std::ranges::find(visited, t.m_Name) == visited.end())
        {
            if (const auto k_S = program.m_Structures->find(t.m_Name);
                k_S != program.m_Structures->end() && (k_S->second->m_InstanceOf || k_S->second->m_Tuple))
            {
                visited.push_back(t.m_Name);
                const bool k_Hit = std::ranges::any_of(k_S->second->m_InstanceArgs,
                                                       [&](const Type& a)
                                                       {
                                                           return TypeMentionsSelfInner(program, a, visited);
                                                       });
                visited.pop_back();
                if (k_Hit)
                {
                    return true;
                }
            }
            if (const auto k_E = program.m_Enumerations->find(t.m_Name);
                k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
            {
                visited.push_back(t.m_Name);
                const bool k_Hit = std::ranges::any_of(k_E->second->m_InstanceArgs,
                                                       [&](const Type& a)
                                                       {
                                                           return TypeMentionsSelfInner(program, a, visited);
                                                       });
                visited.pop_back();
                if (k_Hit)
                {
                    return true;
                }
            }
        }
    }
    return (t.m_Element && TypeMentionsSelfInner(program, *t.m_Element, visited)) ||
           (t.m_Error && TypeMentionsSelfInner(program, *t.m_Error, visited)) ||
           (t.m_Params && std::ranges::any_of(*t.m_Params,
                                              [&](const Type& tp)
                                              {
                                                  return TypeMentionsSelfInner(program, tp, visited);
                                              }));
}

auto TypeMentionsSelf(const Program& program, const Type& t) -> bool
{
    std::vector<TypeName> visited;
    return TypeMentionsSelfInner(program, t, visited);
}

// SO.2 slice 2 (D938, D-B8): an interface (including inherited parent requirements)
// whose every requirement only reads through a `self: &Self` receiver and names
// `Self` nowhere else (no associated types / consts, no generics, no static or
// by-value fns, no `other: &Self`, no `Box<Self>` returns).
auto ReadsThroughSharedSelf(const Program& program, const Interface* interface) -> bool
{
    if (!interface || interface->m_Poisoned)
    {
        return false;
    }
    struct WorkItem
    {
        const Interface* m_Interface = nullptr;
        size_t m_Depth = 0;
    };
    std::vector<WorkItem> worklist{{interface, 0}};
    std::vector<const Interface*> visited;
    bool sawRequirement = false;
    while (!worklist.empty())
    {
        const WorkItem k_Item = worklist.back();
        worklist.pop_back();
        const Interface* cur = k_Item.m_Interface;
        if (!cur || cur->m_Poisoned)
        {
            return false;
        }
        if (std::ranges::find(visited, cur) != visited.end())
        {
            continue;
        }
        if (!cur->m_Types.empty() || !cur->m_Constants.empty() || !cur->m_Generics.empty())
        {
            return false;
        }
        const bool k_AllReadOnly =
            std::ranges::all_of(cur->m_Requirements,
                                [&](const Function& f)
                                {
                                    if (f.m_Parameters.empty() || f.m_Parameters[0].m_Name != "self" ||
                                        f.m_Parameters[0].m_Type.m_Form != Type::Form::SharedReference ||
                                        !f.m_Parameters[0].m_Type.m_Element || !f.m_Generics.empty())
                                    {
                                        return false;
                                    }
                                    const Type& selfElem = *f.m_Parameters[0].m_Type.m_Element;
                                    const bool k_DirectSelf = (selfElem.m_Form == Type::Form::Named ||
                                                               selfElem.m_Form == Type::Form::Parameter) &&
                                                              selfElem.m_Name == "Self" && !selfElem.m_Args;
                                    return k_DirectSelf && !TypeMentionsSelf(program, f.m_Result) &&
                                           std::all_of(f.m_Parameters.begin() + 1, f.m_Parameters.end(),
                                                       [&](const Parameter& p)
                                                       {
                                                           return !TypeMentionsSelf(program, p.m_Type);
                                                       });
                                });
        if (!k_AllReadOnly)
        {
            return false;
        }
        sawRequirement = sawRequirement || !cur->m_Requirements.empty();
        if (!cur->m_Parents.empty() && k_Item.m_Depth >= k_MaxParentExpansionDepth)
        {
            return false;
        }
        visited.push_back(cur);
        for (const auto& parent : cur->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                return false;
            }
            worklist.push_back({parent.m_Resolved, k_Item.m_Depth + 1});
        }
    }
    return sawRequirement;
}

auto SubstituteTemplateArgsText(const std::string& argsText, const std::vector<GenericParam>& generics,
                                const std::vector<Type>& instanceArgs) -> std::string
{
    if (generics.empty() || instanceArgs.empty())
    {
        return argsText;
    }
    const auto k_IdentChar = [](char c)
    {
        return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
    };
    std::string out;
    out.reserve(argsText.size());
    size_t i = 0;
    while (i < argsText.size())
    {
        if (k_IdentChar(argsText[i]))
        {
            const size_t k_Start = i;
            while (i < argsText.size() && k_IdentChar(argsText[i]))
            {
                ++i;
            }
            const bool k_Qualified = (k_Start > 0 && (argsText[k_Start - 1] == '.' || argsText[k_Start - 1] == ':')) ||
                                     (i < argsText.size() && (argsText[i] == '.' || argsText[i] == ':'));
            const std::string_view k_Token(argsText.data() + k_Start, i - k_Start);
            bool replaced = false;
            if (!k_Qualified)
            {
                for (size_t gi = 0; gi < generics.size() && gi < instanceArgs.size(); ++gi)
                {
                    if (generics[gi].m_Name == k_Token)
                    {
                        out += DisplayType(instanceArgs[gi]);
                        replaced = true;
                        break;
                    }
                }
            }
            if (!replaced)
            {
                out.append(k_Token);
            }
            continue;
        }
        out.push_back(argsText[i]);
        ++i;
    }
    return out;
}

auto SubstituteSelfInType(Program& program, const Type& t, const Type& selfType) -> Type
{
    if (!TypeMentionsSelf(program, t))
    {
        return t;
    }
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && t.m_Name == "Self" && !t.m_Args)
    {
        return selfType;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args && !t.m_Args->empty())
        {
            std::vector<TypeArgument> newArgs;
            newArgs.reserve(t.m_Args->size());
            for (const auto& a : *t.m_Args)
            {
                newArgs.push_back(
                    TypeArgument{SubstituteSelfInType(program, a.m_Type, selfType), a.m_Value, a.m_Span, a.m_Resolved});
            }
            Type copy = t;
            copy.m_Args = std::make_shared<TypeArguments>(std::move(newArgs));
            return copy;
        }
        return SubstituteInstanceType(program, t,
                                      [&](const Type& arg)
                                      {
                                          return SubstituteSelfInType(program, arg, selfType);
                                      });
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elems;
        elems.reserve(t.m_Params->size());
        bool changed = false;
        for (const auto& elem : *t.m_Params)
        {
            Type mapped = SubstituteSelfInType(program, elem, selfType);
            if (mapped != elem)
            {
                changed = true;
            }
            elems.push_back(std::move(mapped));
        }
        return changed ? Type::Tuple(std::move(elems)) : t;
    }
    if (t.SignatureLeaf())
    {
        return t.MapSignature(
            [&](const Type& tp)
            {
                return SubstituteSelfInType(program, tp, selfType);
            });
    }
    if (!t.m_Element)
    {
        return t;
    }
    Type element = SubstituteSelfInType(program, *t.m_Element, selfType);
    if (t.m_Form == Type::Form::Result && t.m_Error)
    {
        return Type::Result(std::move(element), SubstituteSelfInType(program, *t.m_Error, selfType));
    }
    if (t.m_Form == Type::Form::Array)
    {
        return RebuildArrayType(std::move(element), t);
    }
    return Type::Compose(t.m_Form, std::move(element));
}

auto SubstituteSelfPure(const Interface& interface, const Type& t, const Type& self) -> Type
{
    if (t.m_Form == Type::Form::Named && t.m_Name == "Self" && !t.m_Args)
    {
        return self;
    }
    if (t.m_Form == Type::Form::Parameter && !t.m_Args && !ProjectionParts(t))
    {
        if (t.m_Name == "Self" || std::ranges::any_of(interface.m_Generics,
                                                      [&](const GenericParam& g)
                                                      {
                                                          return g.m_Name == t.m_Name &&
                                                                 !g.m_Type.m_ParameterScope.Empty() &&
                                                                 g.m_Type.m_ParameterScope == t.m_ParameterScope;
                                                      }))
        {
            return self;
        }
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (!t.m_Args || t.m_Args->empty())
        {
            return t;
        }
        bool changed = false;
        std::vector<TypeArgument> newArgs;
        newArgs.reserve(t.m_Args->size());
        for (const auto& a : *t.m_Args)
        {
            Type mapped = SubstituteSelfPure(interface, a.m_Type, self);
            if (mapped != a.m_Type)
            {
                changed = true;
            }
            newArgs.push_back(TypeArgument{std::move(mapped), a.m_Value, a.m_Span, a.m_Resolved});
        }
        if (!changed)
        {
            return t;
        }
        Type copy = t;
        copy.m_Args = std::make_shared<TypeArguments>(std::move(newArgs));
        return copy;
    }
    if (t.m_Form == Type::Form::Tuple && t.m_Params)
    {
        std::vector<Type> elems;
        elems.reserve(t.m_Params->size());
        bool changed = false;
        for (const auto& elem : *t.m_Params)
        {
            Type mapped = SubstituteSelfPure(interface, elem, self);
            if (mapped != elem)
            {
                changed = true;
            }
            elems.push_back(std::move(mapped));
        }
        return changed ? Type::Tuple(std::move(elems)) : t;
    }
    if (t.SignatureLeaf())
    {
        return t.MapSignature(
            [&](const Type& tp)
            {
                return SubstituteSelfPure(interface, tp, self);
            });
    }
    if (!t.m_Element)
    {
        return t;
    }
    Type element = SubstituteSelfPure(interface, *t.m_Element, self);
    if (t.m_Form == Type::Form::Result && t.m_Error)
    {
        Type err = SubstituteSelfPure(interface, *t.m_Error, self);
        return (element == *t.m_Element && err == *t.m_Error) ? t : Type::Result(std::move(element), std::move(err));
    }
    if (t.m_Form == Type::Form::Array)
    {
        return element == *t.m_Element ? t : RebuildArrayType(std::move(element), t);
    }
    return element == *t.m_Element ? t : Type::Compose(t.m_Form, std::move(element));
}

auto SubstituteInterfaceArg(Program& program, const Interface& child, const std::vector<Type>& childArgs, const Type& t,
                            const Type& selfType) -> Type
{
    Type withSelf = SubstituteSelfInType(program, t, selfType);
    if (child.m_Generics.empty())
    {
        return withSelf;
    }
    std::vector<Type> fullArgs = childArgs;
    for (size_t i = fullArgs.size(); i < child.m_Generics.size(); ++i)
    {
        const auto& def = child.m_Generics[i].m_DefaultType;
        if (!def)
        {
            break;
        }
        fullArgs.push_back(SubstituteSelfInType(program, *def, selfType));
    }
    if (fullArgs.empty())
    {
        return withSelf;
    }
    return SubstituteTypeParams(program, child.m_Generics, fullArgs, withSelf);
}

auto BoundIncludesInterface(Program& program, const Interface* root, const std::vector<Type>& rootArgs,
                            const Interface* target, const std::vector<Type>* targetArgs, const Type& selfType) -> bool
{
    if (!root || root->m_Poisoned || !target || target->m_Poisoned)
    {
        return false;
    }
    struct WorkItem
    {
        const Interface* m_Interface = nullptr;
        std::vector<Type> m_Args;
        size_t m_Depth = 0;
    };
    const std::string k_TargetKey = targetArgs ? BoundArgumentsText(*target, *targetArgs, selfType) : std::string();
    std::vector<WorkItem> worklist;
    std::vector<std::pair<const Interface*, std::string>> visited;
    worklist.push_back({root, rootArgs, 0});
    while (!worklist.empty())
    {
        WorkItem item = std::move(worklist.back());
        worklist.pop_back();
        if (!item.m_Interface || item.m_Interface->m_Poisoned)
        {
            continue;
        }
        const std::string k_Key = BoundArgumentsText(*item.m_Interface, item.m_Args, selfType);
        const bool k_Seen = std::ranges::any_of(visited,
                                                [&](const auto& v)
                                                {
                                                    return v.first == item.m_Interface && v.second == k_Key;
                                                });
        if (k_Seen)
        {
            continue;
        }
        if (item.m_Interface == target && (!targetArgs || k_Key == k_TargetKey))
        {
            return true;
        }
        if (item.m_Depth >= k_MaxParentExpansionDepth)
        {
            continue;
        }
        visited.emplace_back(item.m_Interface, k_Key);
        for (const auto& parent : item.m_Interface->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                continue;
            }
            std::vector<Type> pArgs;
            pArgs.reserve(parent.m_Args.size());
            for (const auto& a : parent.m_Args)
            {
                pArgs.push_back(SubstituteInterfaceArg(program, *item.m_Interface, item.m_Args, a, selfType));
            }
            worklist.push_back({parent.m_Resolved, std::move(pArgs), item.m_Depth + 1});
        }
    }
    return false;
}
} // namespace
// Whether `type` satisfies interface bound `interface`: a checked impl, or (for
// a type parameter in scope) a bound of its own naming the same interface. The
// one place a bound is matched (supertraits extend it here).
auto SatisfiesInterface(Program& program, const Type& type, const Interface* interface,
                        const std::string* specialization) -> bool
{
    if (!interface)
    {
        return false;
    }
    if (BuiltinOperatorConformance(program, type, interface))
    {
        return true;
    }
    // D-B8: `&T` / `&mut T` meets such a bound when `T` does (the instance's
    // calls read through the reference), so `fs::exists(&path)` /
    // `env::var_os(&name)` need no `.view()`.
    if (type.Reference() && type.m_Element && type.m_Element->m_Form == Type::Form::Named &&
        ReadsThroughSharedSelf(program, interface))
    {
        return SatisfiesInterface(program, *type.m_Element, interface);
    }
    if (type.m_Form == Type::Form::Parameter)
    {
        bool met = false;
        EachNamedParameter(ActiveTypeParameters(program), type.m_Name.Str(),
                           [&](const GenericParam& p)
                           {
                               if (!type.m_ParameterScope.Empty() && p.m_Type.m_ParameterScope != type.m_ParameterScope)
                               {
                                   return;
                               }
                               for (size_t j = 0; j < p.m_Interfaces.size(); ++j)
                               {
                                   const auto* bound = p.m_Interfaces[j].second;
                                   static const std::vector<Type> k_EmptyArgs;
                                   const auto& args = j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : k_EmptyArgs;
                                   if (BoundIncludesInterface(program, bound, args, interface, nullptr, type))
                                   {
                                       met = true;
                                   }
                               }
                           });
        return met;
    }
    if (program.m_Conformances.contains({interface, type.m_Name}))
    {
        return true;
    }
    const auto k_Key = ConformanceKey(program, type);
    if (!program.m_Conformances.contains({interface, k_Key}))
    {
        return false;
    }
    // R5c.1 slice 3 (D-C294): a conditional conformance holds for the instances
    // whose args meet its head's bounds.
    const auto k_Heads = program.m_ConformanceConditions.find({interface, k_Key});
    if (k_Heads == program.m_ConformanceConditions.end())
    {
        return true;
    }
    // A query without an operand asks whether any specialization applies. Bound
    // matching and operator dispatch select a single specialization explicitly.
    if (!specialization && !interface->m_Generics.empty())
    {
        for (auto it = program.m_ConformanceHomes.lower_bound({interface, k_Key, ""});
             it != program.m_ConformanceHomes.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == k_Key;
             ++it)
        {
            const bool k_Met = SatisfiesInterface(program, type, interface, &std::get<2>(it->first));
            if (HasThreadBail())
            {
                return false;
            }
            if (k_Met)
            {
                return true;
            }
        }
        return false;
    }
    const auto k_Conditions = k_Heads->second.find(specialization ? *specialization : "");
    if (k_Conditions == k_Heads->second.end())
    {
        return true;
    }
    const std::vector<Type>* args = nullptr;
    std::vector<Type> optArgs;
    if (type.m_Form == Type::Form::Optional && type.m_Element)
    {
        optArgs.push_back(*type.m_Element);
        args = &optArgs;
    }
    else if (type.m_Form == Type::Form::Result && type.m_Element && type.m_Error)
    {
        optArgs.push_back(*type.m_Element);
        optArgs.push_back(*type.m_Error);
        args = &optArgs;
    }
    else if (type.Slice() && type.m_Form == Type::Form::SharedReference && type.m_Element && type.m_Element->m_Element)
    {
        optArgs.push_back(*type.m_Element->m_Element);
        args = &optArgs;
    }
    else if (const auto k_S = program.m_Structures->find(type.m_Name); k_S != program.m_Structures->end())
    {
        args = &k_S->second->m_InstanceArgs;
    }
    else if (const auto k_E = program.m_Enumerations->find(type.m_Name); k_E != program.m_Enumerations->end())
    {
        args = &k_E->second->m_InstanceArgs;
    }
    if (!args)
    {
        return false;
    }
    for (size_t i = 0; i < k_Conditions->second.size(); ++i)
    {
        for (const auto& [k_Bound, k_Written] : k_Conditions->second[i])
        {
            if (i >= args->size() || !SatisfiesBound(program, (*args)[i], k_Bound, k_Written))
            {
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
auto SatisfiesBound(Program& program, const Type& type, const Interface* interface, const std::vector<Type>& written)
    -> bool
{
    if (!interface || interface->m_Generics.empty())
    {
        return SatisfiesInterface(program, type, interface);
    }
    if (type.m_Form == Type::Form::Parameter)
    {
        bool met = false;
        EachNamedParameter(ActiveTypeParameters(program), type.m_Name.Str(),
                           [&](const GenericParam& p)
                           {
                               if (!type.m_ParameterScope.Empty() && p.m_Type.m_ParameterScope != type.m_ParameterScope)
                               {
                                   return;
                               }
                               for (size_t j = 0; j < p.m_Interfaces.size(); ++j)
                               {
                                   const auto* bound = p.m_Interfaces[j].second;
                                   static const std::vector<Type> k_EmptyArgs;
                                   const auto& args = j < p.m_InterfaceArgs.size() ? p.m_InterfaceArgs[j] : k_EmptyArgs;
                                   if (BoundIncludesInterface(program, bound, args, interface, &written, type))
                                   {
                                       met = true;
                                   }
                               }
                           });
        return met;
    }
    if (BuiltinOperatorConformance(program, type, interface) && std::ranges::all_of(written,
                                                                                    [&](const Type& a)
                                                                                    {
                                                                                        return a == type;
                                                                                    }))
    {
        return true; // otherwise a statement conformance (`f32 impl ops::Mul<V>;`)
                     // may claim it
    }
    const auto k_Exact = [&]
    {
        const auto k_Operand = BoundArgumentsText(*interface, written, type);
        return program.m_ConformanceHomes.contains({interface, ConformanceKey(program, type), k_Operand}) &&
               SatisfiesInterface(program, type, interface, &k_Operand);
    };
    // A generic instance's conformance is keyed by its template (args may name
    // its params). Both Eq<Self> and Eq<Other<T>> need the concrete right operand
    // of this instance.
    const auto k_TemplateBound = [&](const auto& instance)
    {
        const bool k_ExactMet = k_Exact();
        if (HasThreadBail())
        {
            return false;
        }
        if (k_ExactMet)
        {
            return true;
        }
        const auto k_Key = ConformanceKey(program, type);
        if (!program.IsLangItem(LangItem::Eq, interface))
        {
            const auto k_RequiredText = BoundArgumentsText(*interface, written, type);
            const auto& generics = instance.m_InstanceOf->m_Generics;
            const auto& instArgs = instance.m_InstanceArgs;
            for (auto it = program.m_ConformanceHomes.lower_bound({interface, k_Key, ""});
                 it != program.m_ConformanceHomes.end() && std::get<0>(it->first) == interface &&
                 std::get<1>(it->first) == k_Key;
                 ++it)
            {
                const std::string& homeArgs = std::get<2>(it->first);
                const bool k_Met = SatisfiesInterface(program, type, interface, &homeArgs);
                if (HasThreadBail())
                {
                    return false;
                }
                if (!k_Met)
                {
                    continue;
                }
                if (SubstituteTemplateArgsText(homeArgs, generics, instArgs) == k_RequiredText)
                {
                    return true;
                }
            }
            return false;
        }
        const Type& required = written.empty() ? type : written.front();
        for (auto it = program.m_ConformanceMethods.lower_bound({interface, k_Key, "", ""});
             it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == k_Key;
             ++it)
        {
            const auto* method = it->second.first;
            if (!method || method->m_Parameters.size() != 2)
            {
                continue;
            }
            const bool k_Met = SatisfiesInterface(program, type, interface, &std::get<2>(it->first));
            if (HasThreadBail())
            {
                return false;
            }
            if (!k_Met)
            {
                continue;
            }
            const Type& rhs = method->m_Parameters[1].m_Type;
            if (method->m_Parameters[0].m_Type == rhs)
            {
                if (required == type)
                {
                    return true;
                }
                continue;
            }
            // As in project_associated, the checker or partitioner can intern a
            // nested parameterized shape while specializing its owner's arguments.
            if (rhs.m_Element)
            {
                const Type k_Substituted = SubstituteTypeParams(program, instance.m_InstanceOf->m_Generics,
                                                                instance.m_InstanceArgs, *rhs.m_Element);
                if (HasThreadBail())
                {
                    return false;
                }
                if (k_Substituted == required)
                {
                    return true;
                }
            }
        }
        return false;
    };
    if (const auto k_S = program.m_Structures->find(type.m_Name);
        k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
    {
        return k_TemplateBound(*k_S->second);
    }
    if (const auto k_E = program.m_Enumerations->find(type.m_Name);
        k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
    {
        return k_TemplateBound(*k_E->second);
    }
    // Built-in conditional conformances (`Option<T>`, `Result<T, E>`, shared `Slice<T>`)
    // store `Self` parametrically (`T?,`, `&T[],`), so exact text lookup on a concrete
    // instance (`u32?,`, `&u32[],`) misses; match `Eq<Self>` through their method entry.
    if (program.IsLangItem(LangItem::Eq, interface) &&
        (type.m_Form == Type::Form::Optional || type.m_Form == Type::Form::Result ||
         (type.Slice() && type.m_Form == Type::Form::SharedReference)))
    {
        const bool k_ExactMet = k_Exact();
        if (HasThreadBail())
        {
            return false;
        }
        if (k_ExactMet)
        {
            return true;
        }
        const Type& required = written.empty() ? type : written.front();
        if (required != type)
        {
            return false;
        }
        const auto k_StripOuter = [](const Type* t) -> const Type*
        {
            return (t->Reference() && t->m_Element && !(t->Slice() && t->m_Form == Type::Form::SharedReference))
                       ? t->m_Element.get()
                       : t;
        };
        const auto k_Key = ConformanceKey(program, type);
        for (auto it = program.m_ConformanceMethods.lower_bound({interface, k_Key, "", ""});
             it != program.m_ConformanceMethods.end() && std::get<0>(it->first) == interface &&
             std::get<1>(it->first) == k_Key;
             ++it)
        {
            const auto* method = it->second.first;
            if (!method || method->m_Parameters.size() != 2)
            {
                continue;
            }
            const bool k_Met = SatisfiesInterface(program, type, interface, &std::get<2>(it->first));
            if (HasThreadBail())
            {
                return false;
            }
            if (!k_Met)
            {
                continue;
            }
            if (*k_StripOuter(&method->m_Parameters[0].m_Type) == *k_StripOuter(&method->m_Parameters[1].m_Type))
            {
                return true;
            }
        }
        return false;
    }
    return k_Exact();
}
auto BoundArgumentsText(const Interface& interface, const std::vector<Type>& written, const Type& self) -> std::string
{
    std::string text;
    for (size_t i = 0; i < interface.m_Generics.size(); ++i)
    {
        if (i < written.size())
        {
            text += DisplayType(SubstituteSelfPure(interface, written[i], self));
        }
        else if (const auto& d = interface.m_Generics[i].m_DefaultType)
        {
            text += DisplayType(SubstituteSelfPure(interface, *d, self));
        }
        text += ',';
    }
    return text;
}
// A bound's display name with its written args (`Mul<f32>`).
auto BoundDisplay(const Program& program, const Interface* interface, const std::vector<Type>& written) -> std::string
{
    std::string out = interface->m_Name;
    for (size_t i = 0; i < written.size(); ++i)
    {
        out += (i ? ", " : "<") + DisplayDiagnosticType(program, written[i]);
    }
    return written.empty() ? out : out + '>';
}
// D740: E0420 when a concrete `argument` meets bound j of `p` (an operator
// interface with `Output`) through a conformance whose Output is not the
// argument itself.
void CheckOutputIsSelf(Program& program, const GenericParam& p, size_t j, const Type& argument,
                       const std::string& where, Source& source, Span span)
{
    const auto* interface = p.m_Interfaces[j].second;
    if (!OutputIsSelf(program, interface) || argument.m_Form == Type::Form::Parameter)
    {
        return;
    }
    GenericParam one = p;
    one.m_Interfaces = {p.m_Interfaces[j]};
    one.m_InterfaceArgs.clear();
    if (j < p.m_InterfaceArgs.size())
    {
        one.m_InterfaceArgs.push_back(p.m_InterfaceArgs[j]);
    }
    const auto k_Written = one.m_InterfaceArgs.empty() ? std::vector<Type>{} : one.m_InterfaceArgs[0];
    const auto k_Output = ProjectAssociated(program, one, argument, ProjectionType(p.m_Type, "Output"));
    if (HasThreadBail())
    {
        return;
    }
    if (k_Output.m_Form == Type::Form::Parameter || k_Output == argument)
    {
        return;
    }
    RecordThreadStop(source, "E0420",
                     "type " + DisplayDiagnosticType(program, argument) + " cannot stand for '" + p.m_Name + "' in " +
                         where + ": its " + BoundDisplay(program, interface, k_Written) + ".Output is " +
                         DisplayDiagnosticType(program, k_Output) + ", but the bound `" + p.m_Name +
                         ": ops::" + BoundDisplay(program, interface, k_Written) + "` means Output = " + p.m_Name +
                         " in the generic body; use a type whose Output is itself",
                     span);
}

} // namespace Agni
