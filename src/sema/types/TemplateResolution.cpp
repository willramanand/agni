#include "sema/types/TemplateResolution.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/ConstArguments.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/LookupDiagnostics.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/Resolve.hpp"
#include "sema/types/ResolveAlias.hpp"
#include "sema/types/VoidResult.hpp"
#include "sema/Visibility.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni
{

// R4c c5: the generic struct / enum template a type path names (no reports;
// nulls when the path names something else).
auto FindTemplate(Program& program, Unit& unit, const std::string& name, Module** owner)
    -> std::pair<Structure*, Enumeration*>
{
    Module* target = &unit.m_Module;
    std::string member = name;
    if (auto selected = FindModuleMember(program, unit, member))
    {
        target = selected->first;
        member = selected->second;
    }
    else if (member.find('.') != std::string::npos)
    {
        return {};
    }
    *owner = target;
    const auto k_Key = target->m_Name + "." + member;
    if (const auto k_S = program.m_Structures->find(k_Key);
        k_S != program.m_Structures->end() && !k_S->second->m_Generics.empty())
    {
        return {k_S->second, nullptr};
    }
    if (const auto k_E = program.m_Enumerations->find(k_Key);
        k_E != program.m_Enumerations->end() && !k_E->second->m_Generics.empty())
    {
        return {nullptr, k_E->second};
    }
    return {};
}
auto ResolveTemplateType(Program& program, Unit& unit, const Type& type, Span span, const LocalNames* locals) -> Type
{
    Source* srcPtr = ActiveUnitSource(unit);
    if (!srcPtr)
    {
        return Type{};
    }
    auto& src = *srcPtr;
    const auto& written = *type.m_Args;
    Module* target = nullptr;
    auto [structure, enumeration] = FindTemplate(program, unit, type.m_Name.Str(), &target);
    TypeAlias* alias = structure || enumeration ? nullptr : FindGenericAlias(program, unit, type.m_Name.Str(), &target);
    if (!structure && !enumeration && !alias)
    {
        // Resolve the bare name first so unknown names, private types and
        // unsupported interface values keep their ordinary diagnostics.
        const auto k_At = GenericNameSpan(src, type.m_Name.Str(), written, span);
        ResolveType(program, unit, Type{type.m_Name}, k_At, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        RecordThreadStop(src, "E0102", "type '" + type.m_Name + "' is not generic; drop the type arguments", k_At);
        return Type{};
    }
    const bool k_IsPublic = structure     ? structure->m_PublicSymbol
                            : enumeration ? enumeration->m_PublicSymbol
                                          : alias->m_PublicSymbol;
    if (target != &unit.m_Module && !k_IsPublic)
    {
        if (alias)
        {
            RecordThreadStop(src, DiagnosticRules::with_subject(
                                      src, "E0111",
                                      "type alias '" + type.m_Name + "' is private to module " + target->m_Name, span,
                                      PrivateDeclaration{target->m_Name, alias->m_Name, alias->m_Span}));
            return Type{};
        }
        RecordThreadStop(src,
                         DiagnosticRules::with_subject(
                             src, "E0111", "type '" + type.m_Name + "' is private to module " + target->m_Name, span,
                             PrivateDeclaration{target->m_Name, structure ? structure->m_Name : enumeration->m_Name,
                                                structure ? structure->m_Span : enumeration->m_Span}));
        return Type{};
    }
    if (const auto k_Selected = FindModuleMember(program, unit, type.m_Name.Str()))
    {
        RequireVisibleMember(program, unit, *target, k_Selected->second, type.m_Name.Str(), span);
        if (HasThreadBail())
        {
            return Type{};
        }
    }
    const bool k_Poisoned = structure     ? structure->m_Poisoned
                            : enumeration ? enumeration->m_Poisoned
                                          : alias->m_Poisoned;
    if (k_Poisoned && !program.m_Navigating)
    {
        RecordThreadPoisoned();
        return Type{};
    }
    if (alias)
    {
        if (const auto& owner = OwnerUnit(program, *target); owner.m_Source)
        {
            Annotations::DeprecationInfo info;
            if (Annotations::ParseLeadingDeprecation(owner.m_Source->m_Text, alias->m_Span.m_Start, alias->m_Span.m_End,
                                                     info))
            {
                EmitDeprecationWarning(program, unit, src, GenericNameSpan(src, type.m_Name.Str(), written, span),
                                       alias->m_Name, info, alias);
            }
        }
    }
    else if (structure)
    {
        if (const auto k_Info = FindDeprecation(structure->m_Annotations))
        {
            EmitDeprecationWarning(program, unit, src, GenericNameSpan(src, type.m_Name.Str(), written, span),
                                   structure->m_Name, *k_Info, structure);
        }
    }
    else if (enumeration)
    {
        if (const auto k_Info = FindDeprecation(enumeration->m_Annotations))
        {
            EmitDeprecationWarning(program, unit, src, GenericNameSpan(src, type.m_Name.Str(), written, span),
                                   enumeration->m_Name, *k_Info, enumeration);
        }
    }
    if (alias && !alias->m_Resolved)
    {
        // The template check (cycles, unknown names) runs once, before any
        // expansion; navigation never resolves (see resolve_type's alias path).
        if (program.m_Navigating)
        {
            RecordThreadPoisoned();
            return Type{};
        }
        ResolveAlias(program, OwnerUnit(program, *target), *alias);
        if (HasThreadBail())
        {
            return Type{};
        }
    }
    const auto& generics = structure     ? structure->m_Generics
                           : enumeration ? enumeration->m_Generics
                                         : alias->m_Generics;
    if (written.size() != generics.size())
    {
        RecordThreadStop(src, "E0102",
                         "type '" + type.m_Name + "' takes " + std::to_string(generics.size()) +
                             " type argument(s), got " + std::to_string(written.size()),
                         GenericNameSpan(src, type.m_Name.Str(), written, span));
        return Type{};
    }
    std::vector<Type> args;
    for (size_t i = 0; i < written.size(); ++i)
    {
        const auto& param = generics[i];
        if (param.m_ConstType)
        {
            args.push_back(ConstTypeArgument(program, unit, param, type.m_Name.Str(), written[i], locals));
            if (HasThreadBail())
            {
                return Type{};
            }
            continue;
        }
        if (written[i].m_Value)
        {
            RecordThreadStop(src, "E0102",
                             "type parameter '" + param.m_Name + "' of '" + type.m_Name +
                                 "' takes a type, not a constant",
                             written[i].m_Span);
            return Type{};
        }
        const bool k_UninitArg = program.IsLangItem(LangItem::Uninit, structure);
        const UninitLinearArrayScope k_UninitScope(k_UninitArg);
        auto arg = written[i].m_Resolved ? written[i].m_Type
                                         : ResolveType(program, unit, written[i].m_Type, written[i].m_Span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (arg.m_Name == "void")
        {
            VoidResultUse::Fail(program, src, written[i].m_Span, ValueRequirement::Kind::TypeArgument);
            return Type{};
        }
        if (!param.m_Ref && !param.m_OwnedBound && !param.m_FnSignature && StoresBorrow(arg))
        {
            RejectBorrowedArgument(program, src, written[i].m_Span, param, arg, type.m_Name.Str(),
                                   BoundOwner(program, generics), false);
            if (HasThreadBail())
            {
                return Type{};
            }
        }
        else if (!param.m_Ref && param.m_FnSignature && param.m_TransferBound && StoresBorrow(arg))
        {
            RecordThreadStop(
                src, DiagnosticRules::make_diagnostic(src, DiagnosticRules::borrow_transfer_capture, written[i].m_Span,
                                                      "closure for '" + param.m_Name + "' in '" + type.m_Name.Str() +
                                                          "' borrows its captures, but a Transfer closure may "
                                                          "outlive this frame (move them in with `fn [move x, "
                                                          "..]`)",
                                                      "pass-closure",
                                                      "Pass a closure whose captures own their data for the "
                                                      "lifetime of the task.",
                                                      param.m_Name));
            return Type{};
        }
        // HX1.4 (L1418): a `<linear U>` parameter of the enclosing body counts too
        // (`let s: Shared<U>? = ..`, a `Box<U>` parameter), not only a linear
        // struct.
        if (!param.m_Linear && (arg.ContainsLinear() || HoldsLinearParameter(program, arg)))
        {
            // DF.4a (D824 for types): a plain `T` may drop or leak a linear argument.
            std::string message = "type ";
            message += DisplayDiagnosticType(program, arg);
            message += " is linear, but '";
            message += param.m_Name;
            message += "' in '";
            message += type.m_Name.Str();
            message += "' does not admit linear types (declare `<linear ";
            message += param.m_Name;
            message += ">`)";
            RecordThreadStop(src, "E0126", message, written[i].m_Span);
            return Type{};
        }
        args.push_back(std::move(arg));
    }
    if (alias)
    {
        // RF2.d.6 (F-035): bounded alias params check their args like an
        // instance's; concrete args before every conformance is known wait in
        // Program::alias_bound_checks.
        const bool k_Bounded =
            std::ranges::any_of(generics,
                                [](const GenericParam& p)
                                {
                                    return p.m_CopyBound || p.m_PlainBound || p.m_ShareBound || p.m_TransferBound ||
                                           p.m_ReloadSafeBound || p.m_RecordBound || p.m_EnumBound || p.m_NoDropBound ||
                                           p.m_OwnedBound || p.m_FnSignature.HasValue() || !p.m_Interfaces.empty();
                                });
        const bool k_Concrete = std::ranges::none_of(args,
                                                     [](const Type& a)
                                                     {
                                                         return TypeMentionsParameter(a);
                                                     });
        if (k_Bounded && !program.m_Navigating)
        {
            if (!k_Concrete || program.m_InstanceBoundsReady)
            {
                CheckInstanceBounds(program, generics, args, alias->m_Name, unit, span);
                if (HasThreadBail())
                {
                    return Type{};
                }
            }
            else
            {
                if (g_ActiveBodyCtx && g_ActiveBodyCtx->m_Speculative)
                {
                    DeferNonInstanceTask();
                    return Type{};
                }
                program.m_AliasBoundChecks.emplace_back(alias, args, &unit, span);
            }
        }
        return ExpandGenericAlias(program, OwnerUnit(program, *target), *alias, std::move(args), type);
    }
    return InstantiateType(program, structure, enumeration, std::move(args), &unit, span);
}

} // namespace Agni
