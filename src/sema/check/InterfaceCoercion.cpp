#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

namespace
{
constexpr size_t k_MaxParentExpansionDepth = 32;

struct ExpandedInterfaceBound
{
    Unit* m_Owner = nullptr;
    const Interface* m_Interface = nullptr;
    std::vector<Type> m_Args;
    std::string m_Key;
    size_t m_Depth = 0;
};

auto FindInterfaceUnitPtr(const Program& program, const Interface* interface) -> Unit*
{
    if (!interface)
    {
        return nullptr;
    }
    for (const auto& u : program.m_Units)
    {
        if (u->m_Module.m_Name == interface->m_ModuleName)
        {
            return u.get();
        }
    }
    return nullptr;
}

auto TypeMentionsSelf(const Program& program, const Type& t) -> bool
{
    if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && t.m_Name == "Self" && !t.m_Args)
    {
        return true;
    }
    if (t.m_Form == Type::Form::Named)
    {
        if (t.m_Args)
        {
            return std::ranges::any_of(*t.m_Args,
                                       [&](const TypeArgument& a)
                                       {
                                           return TypeMentionsSelf(program, a.m_Type);
                                       });
        }
        if (const auto k_S = program.m_Structures->find(t.m_Name);
            k_S != program.m_Structures->end() && k_S->second->m_InstanceOf)
        {
            return std::ranges::any_of(k_S->second->m_InstanceArgs,
                                       [&](const Type& a)
                                       {
                                           return TypeMentionsSelf(program, a);
                                       });
        }
        if (const auto k_E = program.m_Enumerations->find(t.m_Name);
            k_E != program.m_Enumerations->end() && k_E->second->m_InstanceOf)
        {
            return std::ranges::any_of(k_E->second->m_InstanceArgs,
                                       [&](const Type& a)
                                       {
                                           return TypeMentionsSelf(program, a);
                                       });
        }
        return false;
    }
    return (t.m_Element && TypeMentionsSelf(program, *t.m_Element)) ||
           (t.m_Error && TypeMentionsSelf(program, *t.m_Error)) ||
           (t.m_Params && std::ranges::any_of(*t.m_Params,
                                              [&](const Type& tp)
                                              {
                                                  return TypeMentionsSelf(program, tp);
                                              }));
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

auto SubstituteInterfaceBoundArg(Program& program, const Interface& child, const std::vector<Type>& childArgs,
                                 const Type& t, const Type& selfType) -> Type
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

auto ExpandBoundList(Program& program, const GenericParam& param) -> std::vector<ExpandedInterfaceBound>
{
    std::vector<ExpandedInterfaceBound> expanded;
    static const std::vector<Type> k_EmptyArgs;
    for (size_t j = 0; j < param.m_Interfaces.size(); ++j)
    {
        const auto& [k_UnitOf, k_Interface] = param.m_Interfaces[j];
        if (!k_Interface || k_Interface->m_Poisoned)
        {
            continue;
        }
        const auto& args = j < param.m_InterfaceArgs.size() ? param.m_InterfaceArgs[j] : k_EmptyArgs;
        const std::string k_Key = BoundArgumentsText(*k_Interface, args, param.m_Type);
        const bool k_Seen = std::ranges::any_of(expanded,
                                                [&](const ExpandedInterfaceBound& e)
                                                {
                                                    return e.m_Interface == k_Interface && e.m_Key == k_Key;
                                                });
        if (!k_Seen)
        {
            expanded.push_back(
                {k_UnitOf ? k_UnitOf : FindInterfaceUnitPtr(program, k_Interface), k_Interface, args, k_Key, 0});
        }
    }
    for (size_t cursor = 0; cursor < expanded.size(); ++cursor)
    {
        const Interface* current = expanded[cursor].m_Interface;
        const size_t k_Depth = expanded[cursor].m_Depth;
        if (!current || current->m_Poisoned || k_Depth >= k_MaxParentExpansionDepth)
        {
            continue;
        }
        const std::vector<Type> k_CurrentArgs = expanded[cursor].m_Args;
        for (const auto& parent : current->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                continue;
            }
            std::vector<Type> parentArgs;
            parentArgs.reserve(parent.m_Args.size());
            for (const auto& arg : parent.m_Args)
            {
                parentArgs.push_back(SubstituteInterfaceBoundArg(program, *current, k_CurrentArgs, arg, param.m_Type));
            }
            const std::string k_ParentKey = BoundArgumentsText(*parent.m_Resolved, parentArgs, param.m_Type);
            const bool k_Seen =
                std::ranges::any_of(expanded,
                                    [&](const ExpandedInterfaceBound& e)
                                    {
                                        return e.m_Interface == parent.m_Resolved && e.m_Key == k_ParentKey;
                                    });
            if (!k_Seen)
            {
                expanded.push_back({FindInterfaceUnitPtr(program, parent.m_Resolved), parent.m_Resolved,
                                    std::move(parentArgs), k_ParentKey, k_Depth + 1});
            }
        }
    }
    return expanded;
}

auto FindParentArgsFor(Program& program, const Interface* root, const std::vector<Type>& rootArgs,
                       const Interface* target, const Type& selfType) -> std::vector<Type>
{
    if (!root || root->m_Poisoned || !target || target->m_Poisoned)
    {
        return {};
    }
    if (root == target)
    {
        return rootArgs;
    }
    struct Item
    {
        const Interface* m_Interface = nullptr;
        std::vector<Type> m_Args;
        std::string m_Key;
        size_t m_Depth = 0;
    };
    std::vector<Item> worklist;
    worklist.push_back({root, rootArgs, BoundArgumentsText(*root, rootArgs, selfType), 0});
    for (size_t cursor = 0; cursor < worklist.size(); ++cursor)
    {
        const Interface* current = worklist[cursor].m_Interface;
        const size_t k_Depth = worklist[cursor].m_Depth;
        if (!current || current->m_Poisoned || k_Depth >= k_MaxParentExpansionDepth)
        {
            continue;
        }
        const std::vector<Type> k_CurrentArgs = worklist[cursor].m_Args;
        for (const auto& parent : current->m_Parents)
        {
            if (!parent.m_Resolved || parent.m_Resolved->m_Poisoned)
            {
                continue;
            }
            std::vector<Type> parentArgs;
            parentArgs.reserve(parent.m_Args.size());
            for (const auto& arg : parent.m_Args)
            {
                parentArgs.push_back(SubstituteInterfaceBoundArg(program, *current, k_CurrentArgs, arg, selfType));
            }
            if (parent.m_Resolved == target)
            {
                return parentArgs;
            }
            const std::string k_ParentKey = BoundArgumentsText(*parent.m_Resolved, parentArgs, selfType);
            const bool k_Seen =
                std::ranges::any_of(worklist,
                                    [&](const Item& seen)
                                    {
                                        return seen.m_Interface == parent.m_Resolved && seen.m_Key == k_ParentKey;
                                    });
            if (!k_Seen)
            {
                worklist.push_back({parent.m_Resolved, std::move(parentArgs), k_ParentKey, k_Depth + 1});
            }
        }
    }
    return {};
}

auto CollectInterfaceHierarchy(const Interface* root) -> std::vector<const Interface*>
{
    std::vector<const Interface*> visited;
    std::vector<size_t> depths;
    if (!root || root->m_Poisoned)
    {
        return visited;
    }
    visited.push_back(root);
    depths.push_back(0);
    for (size_t cursor = 0; cursor < visited.size(); ++cursor)
    {
        if (depths[cursor] >= k_MaxParentExpansionDepth)
        {
            continue;
        }
        for (const auto& parent : visited[cursor]->m_Parents)
        {
            if (parent.m_Resolved && !parent.m_Resolved->m_Poisoned &&
                std::ranges::find(visited, parent.m_Resolved) == visited.end())
            {
                visited.push_back(parent.m_Resolved);
                depths.push_back(depths[cursor] + 1);
            }
        }
    }
    return visited;
}
} // namespace

auto Checker::BoundSignatureType(const Type& want, const Type& self, Unit& owner, Span span, const Interface* bound)
    -> Type
{
    if (want.m_Form == Type::Form::Named && want.m_Name == "Self")
    {
        return self;
    }
    if (want.m_Form == Type::Form::Named && want.m_Name.StartsWith("Self."))
    {
        // D475: `Self.Name` on a parameter `T` is the projection `T.Name` (the interface
        // check already proved Name is one of its associated types).
        const auto k_Name = want.m_Name.Str().substr(5);
        if (k_Name == "Output" && OutputIsSelf(m_Program, bound))
        {
            return self; // D740: an operator bound's Output is T
        }
        const auto k_Hierarchy = CollectInterfaceHierarchy(bound);
        if (k_Name.ends_with(".Op") && bound)
        {
            const auto k_Method = std::string_view(k_Name).substr(0, k_Name.size() - 3);
            for (const Interface* iface : k_Hierarchy)
            {
                Unit* ifaceOwner = iface == bound ? &owner : FindInterfaceUnitPtr(m_Program, iface);
                if (ifaceOwner)
                {
                    for (const auto& r : iface->m_Requirements)
                    {
                        if (r.m_Name == k_Method && r.m_AsyncFunction)
                        {
                            return ProjectionType(
                                self, k_Name,
                                AsyncRequirementBorrows(m_Program, ifaceOwner, *iface, r, self.ContainsBorrow()));
                        }
                    }
                }
            }
        }
        bool borrows = false;
        bool copies = false;
        bool plainProj = false;
        bool shareProj = false;
        bool transferProj = false;
        bool reloadSafeProj = false;
        for (const Interface* iface : k_Hierarchy)
        {
            Unit* ifaceOwner = iface == bound ? &owner : FindInterfaceUnitPtr(m_Program, iface);
            for (const auto& a : iface->m_Types)
            {
                if (a.m_Name != k_Name)
                {
                    continue;
                }
                borrows = borrows || a.m_Ref;
                copies = copies || AssociatedCopies(a);
                if (ifaceOwner)
                {
                    if (const auto* b = AssociatedTypeBound(m_Program, *ifaceOwner, a))
                    {
                        plainProj = plainProj || b->m_PlainBound;
                        shareProj = shareProj || b->m_ShareBound;
                        transferProj = transferProj || b->m_TransferBound;
                        reloadSafeProj = reloadSafeProj || b->m_ReloadSafeBound;
                    }
                    if (Aborted())
                    {
                        return Type{};
                    }
                }
            }
        }
        return ProjectionType(self, k_Name, borrows, copies, plainProj, shareProj, transferProj, reloadSafeProj);
    }
    if (want.m_Form == Type::Form::Named && want.m_Args && MentionsRequirementSelf(want))
    {
        const auto k_Out = ResolveSelfArgs(m_Program, owner, bound, want, self,
                                           span); // `Poll<Self.Output>`
        return Aborted() ? Type{} : k_Out;
    }
    if (want.m_Form == Type::Form::Named || !(want.m_Element && MentionsRequirementSelf(want)))
    {
        const auto k_Out = ResolveType(m_Program, owner, want, span);
        return Aborted() ? Type{} : k_Out;
    }
    auto element = BoundSignatureType(*want.m_Element, self, owner, span, bound);
    if (Aborted())
    {
        return Type{};
    }
    if (want.m_Form == Type::Form::Result)
    {
        auto error = BoundSignatureType(*want.m_Error, self, owner, span, bound);
        if (Aborted())
        {
            return Type{};
        }
        return Type::Result(std::move(element), std::move(error));
    }
    if (want.m_Form == Type::Form::Array)
    {
        // RF2.d.7 (F-047): `Slice<Self.Item>` / `Self.Item[N]` (requirement_type refused a
        // bare `Self` element); the length folds in the interface's unit.
        if (want.m_Length != Type::k_Unsized && want.m_LengthExpr)
        {
            const auto k_Out = ResolveArrayType(m_Program, owner, std::move(element), *want.m_LengthExpr, nullptr);
            return Aborted() ? Type{} : k_Out;
        }
        return Type::Array(std::move(element), want.m_Length);
    }
    return Type::Compose(want.m_Form, std::move(element));
}
auto Checker::MentionsRequirementSelf(const Type& t) -> bool
{
    return SpellsSelf(t);
}

// A call through a requirement (generic bound or `&I`) returns a borrow from the inputs the
// requirement's `from a[, b]` names (else the borrowed receiver, else the first borrowed
// input), found on the synthesized parameters. Requirements carry only the written names,
// never resolved indices, so the call site must resolve them or its loans fall on `self`.
// D770: the result's only borrows are `ref` projections of `param` (`P.X` or `P.X?`).
auto Checker::CarriedProjection(const Type& result, const std::string& param) -> bool
{
    if (result.m_Form == Type::Form::Optional && result.m_Element)
    {
        return CarriedProjection(*result.m_Element, param);
    }
    const auto k_Parts = ProjectionParts(result);
    return k_Parts && k_Parts->first == param && result.BorrowParameter();
}
void Checker::RequirementBorrowSources(Function& f, const Function& requirement)
{
    if (!f.m_Result.ContainsBorrow() && !requirement.m_AsyncFunction)
    {
        return;
    }
    const auto k_IndexOf = [&](const std::string& name) -> std::optional<size_t>
    {
        for (size_t i = 0; i < f.m_Parameters.size(); ++i)
        {
            if (f.m_Parameters[i].m_Name == name)
            {
                return i;
            }
        }
        return std::nullopt;
    };
    if (!requirement.m_BorrowFrom.empty())
    {
        f.m_BorrowSource = k_IndexOf(requirement.m_BorrowFrom);
        std::vector<size_t> more;
        for (const auto& name : requirement.m_BorrowFromMore)
        {
            if (const auto k_I = k_IndexOf(name))
            {
                more.push_back(*k_I);
            }
        }
        if (!more.empty())
        {
            f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
        }
    }
    if (f.m_BorrowSource)
    {
        return;
    }
    // L-OWN.7: without `from`, methods default to `self` (except async requirements, whose
    // operation frame holds every borrowed input), and non-receiver requirements default to
    // the union of all borrowed parameters.
    if (!requirement.m_AsyncFunction && f.m_Receiver && !f.m_Parameters.empty() &&
        f.m_Parameters[0].m_Type.ContainsBorrow())
    {
        f.m_BorrowSource = 0;
        return;
    }
    std::vector<size_t> more;
    for (size_t i = 0; i < f.m_Parameters.size(); ++i)
    {
        if (f.m_Parameters[i].m_Type.ContainsBorrow())
        {
            if (!f.m_BorrowSource)
            {
                f.m_BorrowSource = i;
            }
            else
            {
                more.push_back(i);
            }
        }
    }
    if (!more.empty())
    {
        f.m_BorrowSourcesMore = std::make_shared<const std::vector<size_t>>(std::move(more));
    }
}
// `qualified` = "I.name" for a static `T.I.name(..)` call (R4-1): only bound I counts,
// and two bounds giving an unqualified `T.name` / `x.name` are E0416.
auto Checker::BoundMethod(const Type& type, const std::string& name, Span span, const std::string* qualified,
                          bool failMissing) -> Function*
{
    const GenericParam* param = nullptr;
    for (auto it = m_ConstForParams.rbegin(); it != m_ConstForParams.rend(); ++it)
    {
        if ((*it)->m_Name == type.m_Name)
        {
            param = *it;
            break;
        }
    }
    if (!param && m_CurrentFunction)
    {
        EachNamedParameter(&m_CurrentFunction->m_Generics, type.m_Name.Str(),
                           [&](const GenericParam& p)
                           {
                               param = &p;
                           });
    }
    if (!param)
    {
        if (!failMissing)
        {
            return nullptr;
        }
        FailNonthrowing(m_S, "E0102", "type parameter '" + type.m_Name + "' has no methods here", span);
        return nullptr;
    }
    auto& slot = m_BoundMethods[{param, qualified ? *qualified : name}];
    if (slot)
    {
        return slot.get();
    }
    const Function* requirement = nullptr;
    const Interface* bound = nullptr;
    Unit* owner = nullptr;
    std::vector<Type> chosenArgs; // D737: the bound's interface args
    const std::string k_InterfaceName =
        qualified ? qualified->substr(0, qualified->size() - name.size() - 1) : std::string();
    bool named = false;
    const auto k_Expanded = ExpandBoundList(m_Program, *param);
    for (const auto& entry : k_Expanded)
    {
        const Interface* iface = entry.m_Interface;
        if (qualified && iface->m_Name != k_InterfaceName)
        {
            continue;
        }
        named = true;
        for (const auto& r : iface->m_Requirements)
        {
            if (r.m_Name != name)
            {
                continue;
            }
            if (requirement)
            {
                // R4-1 slice 2: one rule for `T.name(..)` and `x.name(..)` (old value form:
                // E0101 "rename one"); the qualified calls take the receiver as an argument.
                const std::string k_First = bound == iface ? BoundDisplay(m_Program, bound, chosenArgs) : bound->m_Name;
                const std::string k_Second =
                    bound == iface ? BoundDisplay(m_Program, iface, entry.m_Args) : iface->m_Name;
                std::string message = "bounds of '";
                message.append(param->m_Name).append("' declare '").append(name);
                message.append("' more than once; call '").append(param->m_Name).append(".");
                message.append(k_First).append(".").append(name).append("(..)' or '");
                message.append(param->m_Name).append(".").append(k_Second);
                message.append(".").append(name).append("(..)'");
                FailNonthrowing(m_S, "E0416", message, span);
                return nullptr;
            }
            requirement = &r;
            bound = iface;
            owner = entry.m_Owner;
            chosenArgs = entry.m_Args;
        }
    }
    if (qualified && !named)
    {
        if (!failMissing)
        {
            return nullptr;
        }
        FailNonthrowing(m_S, "E0102", "type parameter '" + param->m_Name + "' has no bound '" + k_InterfaceName + "'",
                        span);
        return nullptr;
    }
    if (!requirement)
    {
        if (!failMissing)
        {
            return nullptr;
        }
        FailNonthrowing(m_S, "E0102",
                        "type parameter '" + param->m_Name + "' has no method '" + name +
                            "': add a bound whose interface declares it",
                        span);
        return nullptr;
    }
    if (!owner)
    {
        owner = &InterfaceUnit(*bound);
    }
    auto f = std::make_unique<Function>();
    f->m_Name = param->m_Name + '.' + (qualified ? *qualified : name);
    f->m_LinkName = "agni_bound$" + m_Module.m_Name + '$' + param->m_Name + '$' + name;
    f->m_BoundInterface = bound;
    if (!chosenArgs.empty())
    {
        f->m_BoundArguments = std::make_shared<const std::vector<Type>>(chosenArgs);
    }
    f->m_Span = requirement->m_Span;
    f->m_Receiver = !requirement->m_AssociatedSyntax && !requirement->m_Parameters.empty() &&
                    requirement->m_Parameters[0].m_Name == "self";
    f->m_UnsafeFunction = requirement->m_UnsafeFunction;
    f->m_PublicSymbol = true;
    {
        // Requirement types are the interface module's: no type parameter of ours there.
        const auto* scope = ActiveTypeParameters(m_Program);
        SetActiveTypeParameters(m_Program, nullptr);
        const struct Restore
        {
            Program& m_Program;
            const std::vector<GenericParam>* m_Scope;
            ~Restore()
            {
                SetActiveTypeParameters(m_Program, m_Scope);
            }
        } k_Restore{m_Program, scope};
        // c7 slice 3: a bound's omitted interface args are its defaults (`Rhs = Self`);
        // c7 slice 5 (D737): a written one (`Mul<f32>`) is already resolved here.
        // H9.3d: a part naming no interface parameter resolves whole, so `ID2D1Image*?` is
        // a pointer (its opaque pointee alone is no value: E0607).
        std::function<bool(const Type&)> namesGeneric = [&](const Type& t)
        {
            const bool k_Named = std::ranges::any_of(bound->m_Generics,
                                                     [&](const GenericParam& g)
                                                     {
                                                         return t.m_Name == g.m_Name;
                                                     });
            return k_Named || (t.m_Element && namesGeneric(*t.m_Element)) || (t.m_Error && namesGeneric(*t.m_Error)) ||
                   (t.m_Params && std::ranges::any_of(*t.m_Params, namesGeneric)) ||
                   (t.m_Args && std::ranges::any_of(*t.m_Args,
                                                    [&](const TypeArgument& a)
                                                    {
                                                        return namesGeneric(a.m_Type);
                                                    }));
        };
        std::function<Type(const Type&)> defaults = [&](const Type& t) -> Type
        {
            if (t.m_Form != Type::Form::Named && !namesGeneric(t))
            {
                return BoundSignatureType(t, param->m_Type, *owner, span, bound);
            }
            if (t.m_Form == Type::Form::Named)
            {
                for (size_t i = 0; i < bound->m_Generics.size(); ++i)
                {
                    const auto& g = bound->m_Generics[i];
                    if (t.m_Name != g.m_Name)
                    {
                        continue;
                    }
                    if (i < chosenArgs.size())
                    {
                        return chosenArgs[i];
                    }
                    if (g.m_DefaultType)
                    {
                        return BoundSignatureType(*g.m_DefaultType, param->m_Type, *owner, span, bound);
                    }
                }
                return BoundSignatureType(t, param->m_Type, *owner, span, bound);
            }
            if (!t.m_Element)
            {
                return BoundSignatureType(t, param->m_Type, *owner, span, bound);
            }
            if (t.SignatureLeaf())
            { // H9.3d: `(extern C fn(void*?))?` keeps its params
                return t.MapSignature(defaults);
            }
            auto element = defaults(*t.m_Element);
            if (Aborted())
            {
                return Type{};
            }
            if (t.m_Form == Type::Form::Result)
            {
                auto error = defaults(*t.m_Error);
                if (Aborted())
                {
                    return Type{};
                }
                return Type::Result(std::move(element), std::move(error));
            }
            if (t.m_Form == Type::Form::Array)
            {
                return RebuildArrayType(std::move(element), t);
            }
            return Type::Compose(t.m_Form, std::move(element));
        };
        for (const auto& p : requirement->m_Parameters)
        {
            auto copy = p;
            copy.m_Type = defaults(p.m_Type);
            if (Aborted())
            {
                return nullptr;
            }
            f->m_Parameters.push_back(std::move(copy));
        }
        if (requirement->m_AsyncFunction)
        {
            const bool k_OpBorrows = bound && AsyncRequirementBorrows(m_Program, owner, *bound, *requirement,
                                                                      param->m_Type.ContainsBorrow());
            f->m_Result = ProjectionType(param->m_Type, requirement->m_Name + ".Op", k_OpBorrows);
        }
        else
        {
            f->m_Result = defaults(requirement->m_Result);
            if (Aborted())
            {
                return nullptr;
            }
        }
    }
    // c7 slice 4: a returned borrow (`index(self: &Self, ..): &Self.Output`) comes from
    // the requirement's `from` or its borrowed receiver, like a module fn's (E0204 rule).
    RequirementBorrowSources(*f, *requirement);
    // DF.3b slice 8 (D770): a `Self.X` (X `ref`) result of a `&Self` / `&mut Self` receiver
    // lies in the loans the receiver's referent holds: D761 makes every impl `from
    // self.field` (never the receiver borrow), so two live items need no receiver loan.
    if (!requirement->m_AsyncFunction && f->m_BorrowSource == 0 && f->m_Receiver && !f->m_BorrowSourcesMore &&
        f->m_Parameters[0].m_Type.Reference() && f->m_Parameters[0].m_Type.m_Element->m_Form == Type::Form::Parameter &&
        CarriedProjection(f->m_Result, f->m_Parameters[0].m_Type.m_Element->m_Name.Str()))
    {
        f->m_BorrowCarried = true;
    }
    f->m_ReplacesParameters.assign(f->m_Parameters.size(), false);
    m_Links.RecordRequirement(f.get(), owner, requirement);
    slot = std::move(f);
    return slot.get();
}
// R4d d1 (spec 11 Object safety, D946): why requirement `r` is not callable through an
// interface reference, or "" when it is. Callable = a `self: &Self` / `&mut Self`
// receiver, no generics of its own, no other `Self` in the signature.
auto Checker::DynRefusal(const Function& r) -> std::string
{
    if (r.m_AsyncFunction)
    {
        return "is `async fn` (returns an unboxed operation type per implementor; "
               "use a generic bound or `std::task::erased::ErasedOp`)";
    }
    if (r.m_AssociatedSyntax || r.m_Parameters.empty() || r.m_Parameters[0].m_Name != "self")
    {
        return "has no `self` receiver (call it on a type: `T.Iface." + r.m_Name + "(..)`)";
    }
    const auto& receiver = r.m_Parameters[0].m_Type;
    if (!receiver.Reference() || !receiver.m_Element || receiver.m_Element->m_Form != Type::Form::Named ||
        receiver.m_Element->m_Name != "Self")
    {
        return "takes `self` by value (an interface reference only borrows)";
    }
    if (!r.m_Generics.empty())
    {
        return "is generic";
    }
    for (size_t i = 1; i < r.m_Parameters.size(); ++i)
    {
        if (MentionsRequirementSelf(r.m_Parameters[i].m_Type))
        {
            return "mentions `Self` in a parameter";
        }
    }
    if (MentionsRequirementSelf(r.m_Result))
    {
        return "returns `Self`";
    }
    return {};
}
auto Checker::InterfaceUnit(const Interface& interface) -> Unit&
{
    for (const auto& u : m_Program.m_Units)
    {
        if (u->m_Module.m_Name == interface.m_ModuleName)
        {
            return *u;
        }
    }
    std::fputs("internal error: interface without a module\n", stderr);
    std::fflush(stderr);
    std::abort();
}
// R4d d1: the synthetic callee of `r.m(..)` with `r: &I` / `&mut I` (a dynamic call through
// the vtable slot of requirement `m`); its receiver parameter is the receiver's own type.
auto Checker::DynMethod(const Type& receiver, const std::string& name, Span span) -> Function*
{
    if (receiver.m_Element->FnInterface())
    {
        FailNonthrowing(m_S, "E0102", Display(receiver) + " has no method '" + name + "'; call the closure as `f(..)`",
                        span);
        return nullptr;
    }
    const Interface* interface = InterfaceOf(m_Program, *receiver.m_Element);
    if (!interface)
    {
        std::fputs("internal error: interface reference without an interface\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    const Function* requirement = nullptr;
    const Interface* reqInterface = interface;
    std::vector<Type> reqArgs;
    int slot = -1;
    const std::string k_Shown = Display(*receiver.m_Element);
    if (!interface->m_EffectiveSlots.empty())
    {
        for (size_t i = 0; i < interface->m_EffectiveSlots.size(); ++i)
        {
            const auto& entry = interface->m_EffectiveSlots[i];
            if (!entry.m_Interface || entry.m_RequirementIndex >= entry.m_Interface->m_Requirements.size())
            {
                continue;
            }
            const auto& candidate = entry.m_Interface->m_Requirements[entry.m_RequirementIndex];
            if (candidate.m_Name != name)
            {
                continue;
            }
            if (requirement && (requirement != &candidate || reqArgs != entry.m_Args))
            {
                std::string message = "method '";
                message.append(name)
                    .append("' of interface '")
                    .append(k_Shown)
                    .append("' is ambiguous between parent interfaces '")
                    .append(BoundDisplay(m_Program, reqInterface, reqArgs))
                    .append("' and '")
                    .append(BoundDisplay(m_Program, entry.m_Interface, entry.m_Args))
                    .append("'");
                FailNonthrowing(m_S, "E0416", message, span);
                return nullptr;
            }
            requirement = &candidate;
            reqInterface = entry.m_Interface;
            reqArgs = entry.m_Args;
            slot = static_cast<int>(i);
        }
    }
    else
    {
        for (size_t i = 0; i < interface->m_Requirements.size(); ++i)
        {
            if (interface->m_Requirements[i].m_Name == name)
            {
                requirement = &interface->m_Requirements[i];
                slot = static_cast<int>(i);
            }
        }
    }
    if (!requirement)
    {
        FailNonthrowing(m_S, "E0102", "interface '" + k_Shown + "' has no method '" + name + "'", span);
        return nullptr;
    }
    if (const auto k_Why = DynRefusal(*requirement); !k_Why.empty())
    {
        FailNonthrowing(m_S, "E0421",
                        "method '" + name + "' of interface '" + k_Shown + "' " + k_Why +
                            ", so it is not callable through `&" + k_Shown + "` (spec 11 Object safety)",
                        span);
        return nullptr;
    }
    if (requirement->m_Parameters[0].m_Type.m_Form == Type::Form::MutableReference &&
        receiver.m_Form != Type::Form::MutableReference)
    {
        FailNonthrowing(m_S, "E0102",
                        "method '" + name + "' takes `self: &mut Self`; call it through `&mut " + k_Shown + "`", span);
        return nullptr;
    }
    for (const auto& made : m_DynMethods)
    {
        if (made->m_DynInterface == interface && made->m_DynSlot == slot && made->m_Parameters[0].m_Type == receiver)
        {
            return made.get(); // hints and the checked call share one callee
        }
    }
    auto f = std::make_unique<Function>();
    f->m_Name = k_Shown + '.' + name;
    f->m_DynInterface = interface;
    f->m_DynSlot = slot;
    f->m_Span = requirement->m_Span;
    f->m_Receiver = true;
    f->m_UnsafeFunction = requirement->m_UnsafeFunction;
    f->m_PublicSymbol = true;
    {
        const auto* scope = ActiveTypeParameters(m_Program);
        SetActiveTypeParameters(m_Program, nullptr);
        const struct Restore
        {
            Program& m_Program;
            const std::vector<GenericParam>* m_Scope;
            ~Restore()
            {
                SetActiveTypeParameters(m_Program, m_Scope);
            }
        } k_Restore{m_Program, scope};
        Unit& owner = InterfaceUnit(*reqInterface);
        std::vector<Type> parentArgs;
        if (reqInterface != interface && !reqInterface->m_Generics.empty())
        {
            if (!reqArgs.empty())
            {
                parentArgs.reserve(reqArgs.size());
                for (const auto& arg : reqArgs)
                {
                    parentArgs.push_back(SubstituteSelfInType(m_Program, arg, *receiver.m_Element));
                }
            }
            else
            {
                parentArgs = FindParentArgsFor(m_Program, interface, {}, reqInterface, *receiver.m_Element);
            }
        }
        std::function<Type(const Type&)> resolveDynType = [&](const Type& t) -> Type
        {
            if (!reqInterface->m_Generics.empty() && !parentArgs.empty())
            {
                if ((t.m_Form == Type::Form::Named || t.m_Form == Type::Form::Parameter) && !t.m_Args)
                {
                    for (size_t gi = 0; gi < reqInterface->m_Generics.size(); ++gi)
                    {
                        if (t.m_Name != reqInterface->m_Generics[gi].m_Name)
                        {
                            continue;
                        }
                        if (gi < parentArgs.size())
                        {
                            return parentArgs[gi];
                        }
                        if (const auto& def = reqInterface->m_Generics[gi].m_DefaultType)
                        {
                            return ResolveType(m_Program, owner, *def, span);
                        }
                    }
                    return ResolveType(m_Program, owner, t, span);
                }
                if (t.m_Form == Type::Form::Named && t.m_Args && !t.m_Args->empty())
                {
                    Type copy = t;
                    auto mappedArgs = std::make_shared<TypeArguments>();
                    mappedArgs->reserve(t.m_Args->size());
                    for (const auto& a : *t.m_Args)
                    {
                        if (a.m_Value)
                        {
                            mappedArgs->push_back(a);
                            continue;
                        }
                        Type mapped = resolveDynType(a.m_Type);
                        if (Aborted())
                        {
                            return Type{};
                        }
                        mappedArgs->push_back(TypeArgument{std::move(mapped), a.m_Value, a.m_Span, true});
                    }
                    copy.m_Args = std::move(mappedArgs);
                    return ResolveType(m_Program, owner, copy, span);
                }
                if (t.m_Form == Type::Form::Tuple && t.m_Params)
                {
                    std::vector<Type> elems;
                    elems.reserve(t.m_Params->size());
                    for (const auto& te : *t.m_Params)
                    {
                        Type mapped = resolveDynType(te);
                        if (Aborted())
                        {
                            return Type{};
                        }
                        elems.push_back(std::move(mapped));
                    }
                    return Type::Tuple(std::move(elems));
                }
                if (t.SignatureLeaf())
                {
                    return t.MapSignature(resolveDynType);
                }
                if (t.m_Form == Type::Form::SharedReference && t.m_Element && t.m_Element->m_ShareQualified)
                {
                    return ResolveType(m_Program, owner, t, span);
                }
                if (t.m_Element)
                {
                    Type elem = resolveDynType(*t.m_Element);
                    if (Aborted())
                    {
                        return Type{};
                    }
                    if (t.m_Form == Type::Form::Result && t.m_Error)
                    {
                        Type err = resolveDynType(*t.m_Error);
                        if (Aborted())
                        {
                            return Type{};
                        }
                        return Type::Result(std::move(elem), std::move(err));
                    }
                    if (t.m_Form == Type::Form::Array)
                    {
                        return RebuildArrayType(std::move(elem), t);
                    }
                    return Type::Compose(t.m_Form, std::move(elem));
                }
            }
            return ResolveType(m_Program, owner, t, span);
        };
        for (size_t i = 0; i < requirement->m_Parameters.size(); ++i)
        {
            auto copy = requirement->m_Parameters[i];
            copy.m_Type = i == 0 ? receiver : resolveDynType(copy.m_Type);
            if (Aborted())
            {
                return nullptr;
            }
            f->m_Parameters.push_back(std::move(copy));
        }
        f->m_Result = resolveDynType(requirement->m_Result);
        if (Aborted())
        {
            return nullptr;
        }
    }
    RequirementBorrowSources(*f, *requirement);
    f->m_ReplacesParameters.assign(f->m_Parameters.size(), false);
    // Hover / go-to-definition link the dynamic call to the requirement, like a bound call.
    m_Links.RecordRequirement(f.get(), &InterfaceUnit(*reqInterface), requirement);
    m_DynMethods.push_back(std::move(f));
    return m_DynMethods.back().get();
}
// A method call's callee: the vtable slot for an `&I` receiver, else find_method's.
auto Checker::AnyMethod(const Type& receiver, const std::string& name, Span span) -> Function*
{
    return receiver.InterfaceReference() ? DynMethod(receiver, name, span) : FindMethod(receiver, name, span);
}
// CI.3 (D-CI3-2): `v.f(..)`'s callee: a method `f` first; with none, a field `f` of
// fn-pointer type (`*field`, the call goes through it like `(v.f)(..)`).
auto Checker::MethodOrField(const Type& receiver, const std::string& name, Span span, const Field** field,
                            bool failMissing) -> Function*
{
    *field = nullptr;
    // A hint sees the original &&I. The checked call already reads the inner
    // interface reference before lookup, so use the same dynamic method here.
    if (receiver.m_Form == Type::Form::SharedReference && receiver.m_Element &&
        receiver.m_Element->m_Form == Type::Form::SharedReference && receiver.m_Element->InterfaceReference())
    {
        return DynMethod(*receiver.m_Element, name, span);
    }
    if (receiver.InterfaceReference())
    {
        return DynMethod(receiver, name, span);
    }
    if (IsOwnedInterfaceType(receiver) && !receiver.OwnedClosure())
    {
        return DynMethod(Type::Compose(Type::Form::MutableReference, *receiver.m_Element), name, span);
    }
    const struct Restore
    {
        const Field**& m_Probe;
        const Field** m_Saved;
        ~Restore()
        {
            m_Probe = m_Saved;
        }
    } k_Restore{m_CallableFieldProbe, m_CallableFieldProbe};
    m_CallableFieldProbe = field;
    Function* f = FindMethod(receiver, name, span, failMissing);
    if (f)
    {
        *field = nullptr;
    }
    return f;
}
// R4d d3 slice 3 (D748): `&c` / `&mut c` of a capturing closure -> `&Fn(A): R` /
// `&mut FnMut(A): R`: a d1 Cast whose one-slot vtable holds the closure's fn (it takes the
// env pointer first, so the data pointer is its `$env`). Loans: the Cast passes its source's
// through like any `&I` (src/borrow), so the env stays borrowed while the ref lives.
void Checker::FnInterfaceCoercion(E& e, const Type& target)
{
    const Type& sig = *target.m_Element;
    const Type k_Concrete = e->m_Type.FnPointer() ? e->m_Type : *e->m_Type.m_Element;
    const std::string k_Mismatch = "expected " + Display(target) + ", found " + Display(e->m_Type);
    const auto k_Found = m_Program.m_Structures->find(k_Concrete.m_Name.Str());
    const auto k_SameSignature = [&](const std::vector<Type>& params, const Type& returns)
    {
        bool same = params.size() == sig.m_Params->size() && returns == *sig.m_Element;
        for (size_t i = 0; same && i < params.size(); ++i)
        {
            same = params[i] == (*sig.m_Params)[i];
        }
        if (!same)
        {
            FailNonthrowing(m_S, "E0423", k_Mismatch + ": the signature differs", e->m_Span);
            return;
        }
    };
    const auto k_ErasedCast = [&](std::string_view link)
    {
        auto cast = MakeExpr();
        cast->m_Kind = Expr::Kind::Cast;
        cast->m_Type = target;
        cast->m_CastType = target;
        cast->m_Span = e->m_Span;
        cast->m_LinkName = link;
        // A `&mut` place (`f: &mut F` passed on) is not copyable: reborrow it as `&mut *f`
        // like any `&mut` argument, so the source stays usable after the call.
        if (e->m_Type.m_Form == Type::Form::MutableReference &&
            (e->m_Kind == Expr::Kind::Name || (e->m_Kind == Expr::Kind::Member && e->m_IsPlace)))
        {
            auto dereference = MakeExpr();
            dereference->m_Kind = Expr::Kind::Dereference;
            dereference->m_Span = e->m_Span;
            dereference->m_Type = *e->m_Type.m_Element;
            dereference->m_IsPlace = true;
            dereference->m_MutablePlace = true;
            const Type k_Reference = e->m_Type;
            dereference->m_Args.push_back(std::move(e));
            auto borrow = MakeExpr();
            borrow->m_Kind = Expr::Kind::Borrow;
            borrow->m_Text = "&mut";
            borrow->m_Span = dereference->m_Span;
            borrow->m_Type = k_Reference;
            borrow->m_Args.push_back(std::move(dereference));
            e = std::move(borrow);
        }
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
    };
    const auto k_Exclusive = [&]
    {
        if (target.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference)
        {
            FailNonthrowing(m_S, "E0423", k_Mismatch + ": a shared reference cannot give exclusive access", e->m_Span);
            return;
        }
    };
    const auto k_CheckTransfer = [&](const Type& checked)
    {
        if (sig.FnInterfaceTransfer() && !MarkerType(m_Program, checked, MarkerKind::Transfer))
        {
            const std::string k_Tail = MarkerFailureTail(m_Program, checked, MarkerKind::Transfer);
            FailNonthrowing(m_S, "E0423",
                            k_Mismatch + ": closure captures do not implement `Transfer`" +
                                (k_Tail.empty() ? std::string{} : " (" + k_Tail + ")"),
                            e->m_Span);
            return;
        }
    };
    // Borrow an already erased owner just like a direct call (D753). The Cast keeps
    // the loan on the owner and loads its {env, vtable} pair without moving the box.
    if (k_Concrete.OwnedClosure() && target.Reference())
    {
        const auto& owned = *k_Concrete.m_Element;
        if (owned.FnInterfaceOnce() && !sig.FnInterfaceOnce())
        {
            FailNonthrowing(m_S, "E0423", k_Mismatch + ": FnOnce consumes its closure; pass it by value", e->m_Span);
            return;
        }
        if (owned.FnInterfaceMutable() && !sig.FnInterfaceMutable() && !sig.FnInterfaceOnce())
        {
            FailNonthrowing(m_S, "E0423", k_Mismatch + ": FnMut needs exclusive access; use `&mut FnMut(..)`",
                            e->m_Span);
            return;
        }
        k_Exclusive();
        if (Aborted())
        {
            return;
        }
        k_SameSignature(*owned.m_Params, *owned.m_Element);
        if (Aborted())
        {
            return;
        }
        if (sig.FnInterfaceTransfer() && !owned.FnInterfaceTransfer())
        {
            FailNonthrowing(m_S, "E0423", k_Mismatch + ": the closure does not implement `Transfer`", e->m_Span);
            return;
        }
        if (sig.FnInterfaceOnce())
        {
            if (e->m_Kind != Expr::Kind::Borrow || e->m_Args.empty() ||
                (e->m_Args[0]->m_Kind != Expr::Kind::Name && e->m_Args[0]->m_Kind != Expr::Kind::Temporary) ||
                e->m_Args[0]->m_Symbol < 0)
            {
                FailNonthrowing(m_S, "E0423", k_Mismatch + ": coerce directly from a closure binding (`&mut f`)",
                                e->m_Span);
                return;
            }
            k_ErasedCast(k_RefOnceVtable);
            e->m_FieldNames = {owned.FnInterfaceOnce() ? "1" : "0"};
            return;
        }
        k_ErasedCast({});
        return;
    }
    // d3 slice 6 (D754): a bounded `&F` / `&mut F` -> `&Fn` / `&mut FnMut`. The vtable
    // depends on F, so the Cast stays open (empty link_name) and each instance fills it
    // (Instantiator::fn_vtable).
    if (k_Concrete.m_Form == Type::Form::Parameter && FnBounded(k_Concrete))
    {
        const auto& bound = *FnBounded(k_Concrete);
        if (target.m_Form == Type::Form::Owner || bound.m_FnBoundOnce ||
            (bound.m_FnBoundMutable && !sig.FnInterfaceMutable()))
        {
            FailNonthrowing(m_S, "E0423",
                            k_Mismatch + ": a `" + k_Concrete.m_Name.Str() + ": " +
                                (bound.m_FnBoundOnce ? "FnOnce" : "FnMut") +
                                "` parameter may need exclusive or consuming access; take it as `" +
                                (bound.m_FnBoundOnce ? "f: F` and call it" : "&mut FnMut(..)`"),
                            e->m_Span);
            return;
        }
        k_Exclusive();
        if (Aborted())
        {
            return;
        }
        k_SameSignature(*bound.m_FnSignature->m_Params, *bound.m_FnSignature->m_Element);
        if (Aborted())
        {
            return;
        }
        if (sig.FnInterfaceTransfer() && !bound.m_TransferBound)
        {
            FailNonthrowing(m_S, "E0423",
                            k_Mismatch + ": parameter `" + k_Concrete.m_Name.Str() + "` lacks `+ Transfer`", e->m_Span);
            return;
        }
        k_ErasedCast({});
        return;
    }
    // SA.9: a native `fn(A): R` pointer conforms to `Fn(A): R` (fn_conformance), so `&p` is
    // an `&Fn(A): R` like any `&I` of a conforming type. Its vtable (D754): the data
    // pointer is the pointer's slot; lowering emits a thunk (Backend::GetPointerThunk)
    // that loads it and calls through it.
    if (k_Concrete.FnPointer())
    {
        if (k_Concrete.CFnPointer())
        {
            FailNonthrowing(m_S, "E0423",
                            k_Mismatch + ": an `extern C fn(..)` pointer does not conform to `Fn`; call it in "
                                         "`unsafe`",
                            e->m_Span);
            return;
        }
        if (target.m_Form == Type::Form::Owner)
        {
            k_SameSignature(*k_Concrete.m_Params, *k_Concrete.m_Element);
            if (Aborted())
            {
                return;
            }
            if (e->m_Kind == Expr::Kind::Name && e->m_Symbol == -1 && !e->m_LinkName.Empty())
            {
                const InternedString k_TargetLink = e->m_LinkName;
                k_ErasedCast(k_StaticFnVtable);
                e->m_FieldNames = {k_TargetLink};
            }
            else
            {
                k_ErasedCast(k_OwnedFnPointerVtable);
            }
            return;
        }
        k_Exclusive();
        if (Aborted())
        {
            return;
        }
        k_SameSignature(*k_Concrete.m_Params, *k_Concrete.m_Element);
        if (Aborted())
        {
            return;
        }
        k_ErasedCast(k_FnPointerVtable);
        return;
    }
    if (k_Concrete.m_Form != Type::Form::Named || k_Found == m_Program.m_Structures->end() ||
        !k_Found->second->m_Closure)
    {
        FailNonthrowing(m_S, "E0423",
                        k_Mismatch + ": only a closure or a `fn(..)` pointer conforms to " + Display(target),
                        e->m_Span);
        return;
    }
    k_Exclusive();
    if (Aborted())
    {
        return;
    }
    k_CheckTransfer(k_Concrete);
    if (Aborted())
    {
        return;
    }
    const Function& closure = *k_Found->second->m_Closure;
    // d4 slice 4 (D756): a body-FnOnce env meets `own FnOnce(..)` (lowering's GetOnceThunk
    // loads the env from the box as slot 0); every other target needs repeat calls.
    if (k_Found->second->m_ClosureOnce && !sig.FnInterfaceOnce())
    {
        FailNonthrowing(m_S, "E0423", k_Mismatch + ": the closure moves a capture out (FnOnce); call it directly",
                        e->m_Span);
        return;
    }
    if (k_Found->second->m_ClosureMutable && !sig.FnInterfaceMutable() && !sig.FnInterfaceOnce())
    {
        FailNonthrowing(m_S, "E0423",
                        k_Mismatch + ": the closure mutates its captures (FnMut); take it as `" +
                            (target.m_Form == Type::Form::Owner ? "own" : "&mut") + " FnMut(..)`",
                        e->m_Span);
        return;
    }
    bool same = closure.m_Parameters.size() == sig.m_Params->size() + 1 && closure.m_Result == *sig.m_Element;
    for (size_t i = 1; same && i < closure.m_Parameters.size(); ++i)
    {
        same = closure.m_Parameters[i].m_Type == (*sig.m_Params)[i - 1];
    }
    if (!same)
    {
        FailNonthrowing(m_S, "E0423", k_Mismatch + ": the closure's signature differs", e->m_Span);
        return;
    }
    auto cast = MakeExpr();
    cast->m_Kind = Expr::Kind::Cast;
    cast->m_Type = target;
    cast->m_CastType = target;
    cast->m_Span = e->m_Span;
    if (target.m_Form == Type::Form::MutableReference && sig.FnInterfaceOnce())
    {
        if (!closure.m_Generics.empty())
        {
            FailNonthrowing(m_S, "E0901", "`&mut FnOnce(..)` from a generic closure is not implemented", e->m_Span);
            return;
        }
        if (e->m_Kind != Expr::Kind::Borrow || e->m_Args.empty() ||
            (e->m_Args[0]->m_Kind != Expr::Kind::Name && e->m_Args[0]->m_Kind != Expr::Kind::Temporary) ||
            e->m_Args[0]->m_Symbol < 0)
        {
            FailNonthrowing(m_S, "E0423", k_Mismatch + ": coerce directly from a closure binding (`&mut f`)",
                            e->m_Span);
            return;
        }
        cast->m_LinkName = k_RefOnceVtable;
        cast->m_FieldNames = {closure.m_LinkName};
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    if (!closure.m_Generics.empty())
    {
        // d3 slice 7 (D755): a generic closure's vtable names its instance: the Cast stays
        // open and each instance fills it (Instantiator::fn_vtable); d4 slice 4 (D756):
        // `own Fn(..)` too.
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    cast->m_LinkName =
        "agni_vt$" + k_Concrete.m_Name.Str() + '$' + sig.m_Name.Str().substr(0, sig.m_Name.Str().find('('));
    cast->m_FieldNames = {closure.m_LinkName};
    cast->m_Args.push_back(std::move(e));
    e = std::move(cast);
}
// R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` -> `own Env`, coerced to `own Fn(..)`
// where one is expected. All-owned rule: an env holding a borrow cannot leave its frame, so
// every capture must be a `[move x]` (or a copied value without loans).
void Checker::BoxedClosure(E& e, ExpectedType expected, ExpectedType callbackResult)
{
    if (expected && expected->OwnedClosure())
    {
        callbackResult = expected->m_Element.get();
    }
    {
        const bool k_PrevOwning = std::exchange(m_OwningClosureContext, true);
        const struct Restore
        {
            bool& m_Slot;
            bool m_Prev;
            ~Restore()
            {
                m_Slot = m_Prev;
            }
        } k_Restore{m_OwningClosureContext, k_PrevOwning};
        Expression(e->m_Args[0], {}, callbackResult);
    }
    if (Aborted())
    {
        return;
    }
    // L-DX.4: a capture-free closure needs no heap box; unwrap to its `fn(..)` value so it
    // coerces to `own Fn..` with null env and zero heap allocations.
    if (e->m_Args[0]->m_Type.FnPointer())
    {
        e = std::move(e->m_Args[0]);
        return;
    }
    const Type k_Env = e->m_Args[0]->m_Type;
    const auto k_Found = m_Program.m_Structures->find(k_Env.m_Name.Str());
    if (k_Env.m_Form != Type::Form::Named || k_Found == m_Program.m_Structures->end() || !k_Found->second->m_Closure)
    {
        FailNonthrowing(m_S, "E0423",
                        "`new fn ..` boxes a capturing closure's env; a closure that captures "
                        "nothing is a `fn(..)` pointer and needs no box",
                        e->m_Span);
        return;
    }
    std::string borrowed;
    for (const auto& field : k_Found->second->m_Fields)
    {
        if (field.m_Type.ContainsBorrow())
        {
            borrowed += (borrowed.empty() ? "'" : ", '") + field.m_Name + "'";
        }
    }
    if (!borrowed.empty())
    {
        auto diagnostic = DiagnosticRules::Error(
            m_S, DiagnosticRules::k_StorageBoxedCapture, e->m_Span,
            "a boxed closure must own its captures (all-owned rule), but it borrows " + borrowed +
                "; move them in with `fn [move x, ..]`",
            "box-closure", "Keep the closure local or capture owned data that can leave this scope.");
        if (diagnostic.m_Facts && e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
            e->m_Args[0]->m_Span.m_End <= m_S.m_Text.size())
        {
            diagnostic.m_Facts->m_Origin.push_back(
                {"capture", m_S.Locate(e->m_Args[0]->m_Span), "this closure borrows " + borrowed});
        }
        RecordStop(m_S, std::move(diagnostic));
        return;
    }
    // Like any other `new`, the box can be dropped without consuming its
    // payload. Check captured fields before erasing the environment.
    if (k_Env.ContainsLinear())
    {
        auto diagnostic = DiagnosticRules::Error(
            m_S, DiagnosticRules::k_LinearStorage, e->m_Span, "a boxed closure cannot own a linear capture",
            "box-closure", "Consume the value outside the closure and capture only non-linear data.");
        if (diagnostic.m_Facts && e->m_Args[0]->m_Span.m_Start < e->m_Args[0]->m_Span.m_End &&
            e->m_Args[0]->m_Span.m_End <= m_S.m_Text.size())
        {
            diagnostic.m_Facts->m_Origin.push_back(
                {"capture", m_S.Locate(e->m_Args[0]->m_Span), "this closure owns a linear value"});
        }
        RecordStop(m_S, std::move(diagnostic));
        return;
    }
    e->m_Type = Type::Compose(Type::Form::Owner, k_Env);
}
void Checker::OwnedInterfaceCoercion(E& e, const Type& target)
{
    const Type k_Concrete = *e->m_Type.m_Element;
    if (k_Concrete.ContainsRefStruct())
    {
        RecordStop(m_S, DiagnosticRules::Error(m_S, DiagnosticRules::k_StorageOwnedRefStruct, e->m_Span,
                                               "a ref struct cannot be placed in owned interface storage" +
                                                   BorrowedInstanceNote(m_Program, k_Concrete),
                                               "allocate", "Store an owned value and borrow it locally when needed."));
        return;
    }
    if (StoresBorrow(k_Concrete))
    {
        RecordStop(m_S, DiagnosticRules::Error(m_S, DiagnosticRules::k_StorageOwnedBorrow, e->m_Span,
                                               "owned interface storage cannot contain borrowed references", "allocate",
                                               "Store an owned value and borrow it locally when needed."));
        return;
    }
    if (k_Concrete.ContainsLinear())
    {
        std::string message = "a linear value cannot be placed in owned interface storage";
        message += LinearConsumeHint(m_Program, k_Concrete);
        RecordStop(m_S, DiagnosticRules::Error(
                            m_S, DiagnosticRules::k_LinearStorage, e->m_Span, std::move(message), "allocate",
                            "Keep this value outside owned interface storage and consume it explicitly."));
        return;
    }
    InterfaceCoercion(e, target);
}
// `own Env` -> `own Fn(..)`: the d1 vtable Cast of fn_interface_coercion over an owner (the
// data pointer is the box); the source moves into the fat owner.
void Checker::OwnedClosureCoercion(E& e, const Type& target)
{
    if (e->m_IsPlace && e->m_Kind == Expr::Kind::Name)
    {
        auto name = MakeExpr();
        name->m_Kind = Expr::Kind::Name;
        name->m_Text = e->m_Text;
        name->m_Span = e->m_Span;
        auto moved = MakeExpr();
        moved->m_Kind = Expr::Kind::Move;
        moved->m_Text = "move";
        moved->m_Span = e->m_Span;
        moved->m_Args.push_back(std::move(name));
        e = std::move(moved);
        Expression(e);
        if (Aborted())
        {
            return;
        }
    }
    FnInterfaceCoercion(e, target);
}
// R4d d1: `&T` / `&mut T` -> `&I` / `&mut I` for a T implementing I: a Cast carrying the
// (T, I) vtable (link_name) and its slots in requirement order (field_names; "" = a
// requirement not callable through `&I`, D946). Layout: notes history.md#r4-foundations d1.
void Checker::InterfaceCoercion(E& e, const Type& target)
{
    const Interface* interface = InterfaceOf(m_Program, *target.m_Element);
    const Type k_Concrete = *e->m_Type.m_Element;
    const std::string k_Shown = Display(*target.m_Element);
    if (!interface)
    {
        std::fputs("internal error: interface reference without an interface\n", stderr);
        std::fflush(stderr);
        std::abort();
    }
    if (target.ShareQualifiedInterfaceRef() && e->m_Type.m_Form != Type::Form::SharedReference)
    {
        FailNonthrowing(m_S, "E0102",
                        "expected " + Display(target) + ", found " + Display(e->m_Type) +
                            ": a qualified shared interface reference requires a shared reference",
                        e->m_Span);
        return;
    }
    if (target.m_Form == Type::Form::MutableReference && e->m_Type.m_Form != Type::Form::MutableReference)
    {
        FailNonthrowing(m_S, "E0102",
                        "expected " + Display(target) + ", found " + Display(e->m_Type) +
                            ": a shared reference cannot give exclusive access",
                        e->m_Span);
        return;
    }
    if ((k_Concrete.m_Form != Type::Form::Named && k_Concrete.m_Form != Type::Form::Parameter) ||
        !Satisfies(k_Concrete, interface))
    {
        FailNonthrowing(m_S, "E0102",
                        "expected " + Display(target) + ", found " + Display(e->m_Type) + ": " + Display(k_Concrete) +
                            " does not implement " + k_Shown,
                        e->m_Span);
        return;
    }
    if (target.ShareQualifiedInterfaceRef() && !MarkerType(m_Program, k_Concrete, MarkerKind::Share))
    {
        const std::string k_Tail = MarkerFailureTail(m_Program, k_Concrete, MarkerKind::Share);
        FailNonthrowing(m_S, "E0863",
                        "expected " + Display(target) + ", found " + Display(e->m_Type) + ": " + Display(k_Concrete) +
                            " does not implement `Share`" + k_Tail,
                        e->m_Span);
        return;
    }
    auto cast = MakeExpr();
    cast->m_Kind = Expr::Kind::Cast;
    cast->m_Type = target;
    cast->m_CastType = target;
    cast->m_Span = e->m_Span;
    cast->m_DynInterface = interface;
    // d1b: `&T` with T a type parameter (or an instance naming one) inside a generic body:
    // the instance clone picks the vtable of the substituted type (empty link_name here).
    // field_names marks each slot: "" = not callable through `&I`, "?" = to resolve.
    if (NeedsSubstitution(k_Concrete))
    {
        if (!interface->m_EffectiveSlots.empty())
        {
            for (const auto& entry : interface->m_EffectiveSlots)
            {
                if (!entry.m_Interface || entry.m_RequirementIndex >= entry.m_Interface->m_Requirements.size())
                {
                    cast->m_FieldNames.emplace_back();
                    continue;
                }
                const auto& r = entry.m_Interface->m_Requirements[entry.m_RequirementIndex];
                cast->m_FieldNames.emplace_back(DynRefusal(r).empty() ? "?" : "");
            }
        }
        else
        {
            for (const auto& r : interface->m_Requirements)
            {
                cast->m_FieldNames.emplace_back(DynRefusal(r).empty() ? "?" : "");
            }
        }
        cast->m_Args.push_back(std::move(e));
        e = std::move(cast);
        return;
    }
    // d1b: a generic instance's slots are its template's methods instantiated with the
    // instance's args (dyn_slot_calls); the vtable symbol names the instance type.
    const std::vector<Type>* instanceArgs = nullptr;
    if (const auto k_Structure = m_Program.m_Structures->find(k_Concrete.m_Name);
        k_Structure != m_Program.m_Structures->end() && k_Structure->second->m_InstanceOf)
    {
        instanceArgs = &k_Structure->second->m_InstanceArgs;
    }
    else if (const auto k_Enumeration = m_Program.m_Enumerations->find(k_Concrete.m_Name);
             k_Enumeration != m_Program.m_Enumerations->end() && k_Enumeration->second->m_InstanceOf)
    {
        instanceArgs = &k_Enumeration->second->m_InstanceArgs;
    }
    std::vector<std::shared_ptr<const InstanceCall>> slotCalls;
    const std::string k_Key = ConformanceKey(m_Program, k_Concrete);
    std::vector<std::string> slots;
    const bool k_HasEffective = !interface->m_EffectiveSlots.empty();
    const size_t k_SlotCount = k_HasEffective ? interface->m_EffectiveSlots.size() : interface->m_Requirements.size();
    for (size_t i = 0; i < k_SlotCount; ++i)
    {
        const Interface* slotInterface = interface;
        size_t reqIndex = i;
        const std::vector<Type>* slotArgs = nullptr;
        if (k_HasEffective)
        {
            slotInterface = interface->m_EffectiveSlots[i].m_Interface;
            reqIndex = interface->m_EffectiveSlots[i].m_RequirementIndex;
            slotArgs = &interface->m_EffectiveSlots[i].m_Args;
        }
        if (!slotInterface || reqIndex >= slotInterface->m_Requirements.size())
        {
            slots.emplace_back();
            slotCalls.emplace_back();
            continue;
        }
        const auto& r = slotInterface->m_Requirements[reqIndex];
        if (!DynRefusal(r).empty())
        {
            slots.emplace_back();
            slotCalls.emplace_back();
            continue;
        }
        const Function* method = nullptr;
        const std::string k_SlotSpec =
            slotInterface->m_Generics.empty()
                ? std::string{}
                : BoundArgumentsText(*slotInterface,
                                     slotInterface == interface ? std::vector<Type>{}
                                     : (slotArgs && !slotArgs->empty())
                                         ? *slotArgs
                                         : FindParentArgsFor(m_Program, interface, {}, slotInterface, k_Concrete),
                                     k_Concrete);
        if (const auto k_Met = m_Program.m_ConformanceMethods.find({slotInterface, k_Key, k_SlotSpec, r.m_Name});
            k_Met != m_Program.m_ConformanceMethods.end())
        {
            method = k_Met->second.first;
        }
        if (!method && slotInterface != interface)
        {
            const std::string k_ChildSpec =
                interface->m_Generics.empty() ? std::string{} : BoundArgumentsText(*interface, {}, k_Concrete);
            if (const auto k_Met = m_Program.m_ConformanceMethods.find({interface, k_Key, k_ChildSpec, r.m_Name});
                k_Met != m_Program.m_ConformanceMethods.end())
            {
                method = k_Met->second.first;
            }
        }
        if (!method)
        {
            method = FindMethod(k_Concrete, r.m_Name, e->m_Span);
            if (Aborted())
            {
                return;
            }
        }
        const size_t k_OwnerParams = instanceArgs ? instanceArgs->size() : 0;
        if (!method || method->m_LinkName.empty() || method->m_Generics.size() != k_OwnerParams ||
            (instanceArgs && !method->m_Generics.empty() && method->m_OwnerGenerics != k_OwnerParams))
        {
            FailNonthrowing(m_S, "E0901",
                            "method '" + r.m_Name + "' of " + Display(k_Concrete) + " for `&" + k_Shown +
                                "` is not implemented yet (a default body or a built-in operator)",
                            e->m_Span);
            return;
        }
        if (method->m_Generics.empty())
        {
            slots.push_back(method->m_LinkName);
            slotCalls.emplace_back();
            continue;
        }
        auto call = std::make_shared<InstanceCall>();
        call->m_Generic = method;
        call->m_Args = *instanceArgs;
        slots.push_back(InstanceLinkName(method->m_LinkName, call->m_Args));
        slotCalls.push_back(std::move(call));
    }
    cast->m_LinkName = "agni_vt$" + (instanceArgs ? k_Concrete.m_Name.Str() : k_Key) + '$' + interface->m_ModuleName +
                       '.' + interface->m_Name;
    cast->m_FieldNames = std::move(slots);
    if (std::ranges::any_of(slotCalls,
                            [](const auto& c)
                            {
                                return c != nullptr;
                            }))
    {
        const EffectCaptureScope k_FxScope(m_Program);
        if (auto effect = k_FxScope.Recorder())
        {
            effect->DynamicCall(*interface, k_Concrete, slotCalls);
        }
        cast->m_DynSlotCalls =
            std::make_shared<const std::vector<std::shared_ptr<const InstanceCall>>>(std::move(slotCalls));
    }
    cast->m_Args.push_back(std::move(e));
    e = std::move(cast);
}

} // namespace Agni
