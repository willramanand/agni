#include "sema/passes/MarkerDeclarations.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/QualifiedMember.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

// H4.1 / LC3 / LC6: conformance to builtin marker or capability (`Share`,
// `Transfer`, `ReloadSafe`, `Copy`, `Plain`, not a user item so named).
auto IsMarkerOverride(const Unit& unit, const ConformanceDecl& decl) -> bool
{
    const std::string k_Path = decl.m_InterfaceType.m_Name;
    return (k_Path == "Share" || k_Path == "Transfer" || k_Path == "ReloadSafe" || k_Path == "Copy" ||
            k_Path == "Plain" || k_Path == "NoDrop" || k_Path == "Owned") &&
           !HasScopeItem(unit, k_Path);
}

namespace
{
// R5c.1 slice 3 (D-R5c.11, D-C294): conditional conformance `Box<T: ops::Eq>
// impl ops::Eq;` in Box's own module (the one statement form a local type
// keeps: a declaration head has no place for conditions). It becomes a list
// item of Box (owner set, statement cleared) whose statement_generics are the
// conditions: only instances whose args meet them conform
// (satisfies_interface), and a bounded member `fn Box<T: ops::Eq>.eq` may serve
// it.
auto ConditionalConformance(Module& module, ConformanceDecl& decl) -> bool
{
    const std::string k_Target = decl.m_Target.m_Name.Str();
    const auto k_SameParams = [&](const std::vector<GenericParam>& generics)
    {
        if (generics.size() != decl.m_StatementGenerics.size())
        {
            return false;
        }
        for (size_t i = 0; i < generics.size(); ++i)
        {
            const auto& sg = decl.m_StatementGenerics[i];
            if (generics[i].m_ConstType)
            {
                if (!ConstHeadParamMatches(generics[i], sg))
                {
                    return false;
                }
            }
            else if (generics[i].m_Name != sg.m_Name || sg.m_ConstType)
            {
                return false;
            }
        }
        return true;
    };
    for (size_t i = 0; i < module.m_Structures.size(); ++i)
    {
        if (module.m_Structures[i].m_Name == k_Target && k_SameParams(module.m_Structures[i].m_Generics))
        {
            decl.m_Owner = i;
            decl.m_OwnerEnumeration = false;
            decl.m_Statement = false;
            return true;
        }
    }
    for (size_t i = 0; i < module.m_Enumerations.size(); ++i)
    {
        if (module.m_Enumerations[i].m_Name == k_Target && k_SameParams(module.m_Enumerations[i].m_Generics))
        {
            decl.m_Owner = i;
            decl.m_OwnerEnumeration = true;
            decl.m_Statement = false;
            return true;
        }
    }
    return false;
}
// H4.1 (spec 12 rule 7, history.md#memory-model E): whether a `///` line sits
// directly above the declaration whose first token is at `offset`. RF2.d.6
// (D1097): a declaration's span starts at its first `@` annotation, so the
// `///` block may sit above the annotations or between them and the head
// (`@layout::align(8)` / `/// invariant` / `struct X impl ..`).
auto TrimmedLine(std::string_view text, size_t from, size_t to) -> std::string_view
{
    const auto k_Line = text.substr(from, to - from);
    const size_t k_First = k_Line.find_first_not_of(" \t");
    return k_First == std::string_view::npos ? std::string_view{} : k_Line.substr(k_First);
}
auto DocCommentAbove(std::string_view text, size_t offset) -> bool
{
    size_t lineFrom = offset == 0 ? 0 : text.rfind('\n', offset - 1);
    lineFrom = lineFrom == std::string_view::npos || offset == 0 ? 0 : lineFrom + 1;
    // Downward from the span start: `@` annotation lines, then any `///` before
    // the head.
    for (size_t at = lineFrom; TrimmedLine(text, at, text.size()).starts_with('@');)
    {
        const size_t k_End = text.find('\n', at);
        if (k_End == std::string_view::npos)
        {
            break;
        }
        at = k_End + 1;
        const size_t k_NextEnd = std::min(text.find('\n', at), text.size());
        if (TrimmedLine(text, at, k_NextEnd).starts_with("///"))
        {
            return true;
        }
    }
    // Upward: the line directly above, skipping annotation lines.
    while (lineFrom > 0)
    {
        const size_t k_End = lineFrom - 1; // the '\n' ending the line above
        const size_t k_Previous = k_End == 0 ? std::string_view::npos : text.rfind('\n', k_End - 1);
        const size_t k_From = k_Previous == std::string_view::npos ? 0 : k_Previous + 1;
        const auto k_Line = TrimmedLine(text, k_From, k_End);
        if (k_Line.starts_with("///"))
        {
            return true;
        }
        if (!k_Line.starts_with('@'))
        {
            return false;
        }
        lineFrom = k_From;
    }
    return false;
}
// H4.1b / LC3 / LC6: per-parameter needs for statement forms (`need_mode`:
// 0=markers, 1=Copy promise, 2=Plain promise, 3=opt-out).
auto MarkerNeeds(const Unit& unit, const ConformanceDecl& decl, const std::vector<GenericParam>& generics,
                 uint8_t needMode, SemaBailKind& bail) -> std::vector<uint8_t>
{
    bail = SemaBailKind::None;
    auto& source = *unit.m_Source;
    const std::string& path = decl.m_InterfaceType.m_Name;
    const char* condCode = needMode == 1 ? "E0102" : needMode == 2 ? "E0832" : path == "ReloadSafe" ? "E0864" : "E0863";
    std::vector<uint8_t> needs;
    std::vector<std::pair<std::string, Span>> names;
    bool any = false;
    if (!decl.m_StatementGenerics.empty())
    {
        for (const auto& p : decl.m_StatementGenerics)
        {
            if (needMode == 3 && !p.m_Bounds.empty())
            {
                bail =
                    FailNonThrowing(source, condCode,
                                    "`impl not " + path + "` cannot have conditional type-parameter bounds", p.m_Span);
                return {};
            }
            names.emplace_back(p.m_Name, p.m_Span);
            uint8_t need = 0;
            for (const auto& bound : p.m_Bounds)
            {
                if (HasScopeItem(unit, bound) || p.m_ConstType)
                {
                    std::string msg = "unsupported conditional parameter bound '";
                    msg += p.m_Name;
                    msg += ": ";
                    msg += bound;
                    msg += "' on `";
                    msg += path;
                    msg += '`';
                    bail = FailNonThrowing(source, condCode, msg, p.m_Span);
                    return {};
                }
                if (needMode == 1)
                {
                    if (bound != "Copy" && bound != "Plain")
                    {
                        bail = FailNonThrowing(source, "E0102",
                                               "a `Copy` promise bounds its parameters by `Copy` or "
                                               "`Plain` only; '" +
                                                   p.m_Name + ": " + bound + "' is not allowed",
                                               p.m_Span);
                        return {};
                    }
                    need |= bound == "Copy" ? k_MarkerNeedCopy : k_MarkerNeedPlain;
                }
                else if (needMode == 2)
                {
                    if (bound != "Plain")
                    {
                        bail = FailNonThrowing(source, "E0832",
                                               "a `Plain` promise bounds its parameters by `Plain` "
                                               "only; '" +
                                                   p.m_Name + ": " + bound + "' is not allowed",
                                               p.m_Span);
                        return {};
                    }
                    need |= k_MarkerNeedPlain;
                }
                else
                {
                    if (bound != "Share" && bound != "Transfer" && bound != "ReloadSafe")
                    {
                        std::string message = "a marker statement bounds its parameters by "
                                              "`Share` / `Transfer` / `ReloadSafe` only; '";
                        message += p.m_Name;
                        message += ": ";
                        message += bound;
                        message += "' is not a marker condition";
                        auto d = DiagnosticRules::Error(source, DiagnosticRules::k_MarkerCondition, p.m_Span,
                                                        std::move(message), "constrain-marker",
                                                        "Review the declaration and restrict its conditions to marker "
                                                        "bounds.");
                        if (d.m_Facts)
                        {
                            d.m_Facts->m_Place = p.m_Name;
                            if (decl.m_InterfaceSpan.m_Start < decl.m_InterfaceSpan.m_End &&
                                decl.m_InterfaceSpan.m_End <= source.m_Text.size())
                            {
                                d.m_Facts->m_Origin.push_back({"contract", source.Locate(decl.m_InterfaceSpan),
                                                               "this marker depends on the condition"});
                            }
                        }
                        bail = RecordStop(source, std::move(d));
                        return {};
                    }
                    need |= bound == "Share"      ? k_MarkerNeedShare
                            : bound == "Transfer" ? k_MarkerNeedTransfer
                                                  : k_MarkerNeedReloadSafe;
                }
            }
            any = any || need != 0;
            needs.push_back(need);
        }
    }
    else if (decl.m_Target.m_Args)
    {
        for (const auto& argument : *decl.m_Target.m_Args)
        {
            if (argument.m_Value || argument.m_Type.m_Form != Type::Form::Named || argument.m_Type.m_Args ||
                argument.m_Type.m_Name.Str().find("::") != std::string::npos)
            {
                auto d = DiagnosticRules::Error(source, DiagnosticRules::k_MarkerArguments, decl.m_TargetSpan,
                                                "a capability statement names the type's parameters "
                                                "(`Wrap<T: Copy> impl Copy;`), not type arguments",
                                                "declare-marker",
                                                "Review the declaration for every instance before naming the "
                                                "declared "
                                                "parameters.");
                if (argument.m_Span.m_Start < argument.m_Span.m_End && argument.m_Span.m_End <= source.m_Text.size() &&
                    d.m_Facts)
                {
                    d.m_Facts->m_Origin.push_back(
                        {"expression", source.Locate(argument.m_Span), "this argument is not a parameter name"});
                }
                bail = RecordStop(source, std::move(d));
                return {};
            }
            names.emplace_back(argument.m_Type.m_Name.Str(), argument.m_Span);
            needs.push_back(0);
        }
    }
    if (needs.size() != generics.size() && (!needs.empty() || !generics.empty()))
    {
        std::string message = "'";
        message += decl.m_Target.m_Name.Str();
        message += "' has ";
        message += std::to_string(generics.size());
        message += " type parameter(s); the statement names ";
        message += std::to_string(needs.size());
        bail = FailNonThrowing(source, "E0102", message, decl.m_TargetSpan);
        return {};
    }
    for (size_t i = 0; i < names.size(); ++i)
    {
        if (names[i].first != generics[i].m_Name)
        {
            std::string message = "a capability statement names the type's parameters as "
                                  "declared: '";
            message += generics[i].m_Name;
            message += "', not '";
            message += names[i].first;
            message += "' (a head is every instance, not one type argument)";
            auto d = DiagnosticRules::Error(source, DiagnosticRules::k_MarkerParameters, names[i].second,
                                            std::move(message), "declare-marker",
                                            "Use the declared parameter names in order after reviewing the "
                                            "declaration.");
            if (generics[i].m_Span.m_Start < generics[i].m_Span.m_End &&
                generics[i].m_Span.m_End <= source.m_Text.size() && d.m_Facts)
            {
                d.m_Facts->m_Origin.push_back({"declaration", source.Locate(generics[i].m_Span),
                                               "parameter '" + generics[i].m_Name + "' is declared here"});
            }
            bail = RecordStop(source, std::move(d));
            return {};
        }
    }
    return any ? needs : std::vector<uint8_t>{};
}
} // namespace
// H4.1: `struct T impl unsafe Share { .. }` / `impl unsafe Transfer` sets the
// declaration's override before any bound reads it; the declaration needs a
// `///` invariant comment (E0863). The safe spelling `impl Share` is E0863 too
// (the property is inferred). H4.1b (D-H4.2): the statement form `Mutex<T:
// Transfer> impl unsafe Share;` (in the type's own module only, the marker
// exception to E0415; `///` above the statement) grants the marker to the
// instances whose arguments meet the head's bounds (marker_rule).
void RegisterMarkerOverrides(Unit& unit, DeclarationRecovery& recovery)
{
    auto& module = unit.m_Module;
    auto& source = *unit.m_Source;
    std::set<std::pair<std::string, uint8_t>> seen; // (type, capability) already declared
    for (auto& decl : module.m_Conformances)
    {
        const std::string k_Path = decl.m_InterfaceType.m_Name;
        if (!IsMarkerOverride(unit, decl))
        {
            if (decl.m_Negated)
            {
                recovery.Check(source, decl,
                               [&]() -> SemaBailKind
                               {
                                   return FailNonThrowing(
                                       source, "E0863",
                                       "`impl not " + k_Path +
                                           "` is not supported; `impl not ...` supports only `Share`, "
                                           "`Transfer`, `ReloadSafe`, and `Copy`",
                                       decl.m_InterfaceSpan);
                               });
                continue;
            }
            if (!decl.m_StatementGenerics.empty() && !ConditionalConformance(module, decl))
            {
                const bool k_MayBeForeignOrOpt =
                    (decl.m_Target.m_Name == "Option" && !decl.m_Target.m_Args && !HasScopeItem(unit, "Option")) ||
                    (decl.m_Target.m_Name == "Result" && !decl.m_Target.m_Args && !HasScopeItem(unit, "Result")) ||
                    (decl.m_Target.m_Name == "Slice" && !decl.m_Target.m_Args && !HasScopeItem(unit, "Slice")) ||
                    decl.m_Target.m_Name.Str().find('.') != std::string::npos;
                if (!k_MayBeForeignOrOpt)
                {
                    recovery.Check(source, decl,
                                   [&]() -> SemaBailKind
                                   {
                                       return FailNonThrowing(
                                           source, "E0102",
                                           "a bounded statement head (`Box<T: ops::Eq> impl ops::Eq;`) "
                                           "names a generic struct / enum of this module and all its "
                                           "parameters in order, or `Option<T: ...>` / a module-qualified "
                                           "foreign generic type, or a conditional capability promise / "
                                           "marker statement",
                                           decl.m_TargetSpan);
                                   });
                }
            }
            continue;
        }
        recovery.Check(
            source, decl,
            [&]() -> SemaBailKind
            {
                const bool k_IsCopy = k_Path == "Copy";
                const bool k_IsPlain = k_Path == "Plain";
                const bool k_IsReloadSafe = k_Path == "ReloadSafe";
                const char* capCode = k_IsPlain ? "E0832" : k_IsCopy ? "E0102" : k_IsReloadSafe ? "E0864" : "E0863";
                if (decl.m_InterfaceType.m_Args)
                {
                    return FailNonThrowing(source, capCode, "'" + k_Path + "' takes no type arguments",
                                           decl.m_InterfaceSpan);
                }
                if (decl.m_Negated && k_IsPlain)
                {
                    return FailNonThrowing(source, "E0863",
                                           "`impl not Plain` is not supported; `impl not ...` supports only "
                                           "`Share`, `Transfer`, `ReloadSafe`, and `Copy`",
                                           decl.m_InterfaceSpan);
                }
                if (!decl.m_Negated && !decl.m_UnsafeMarker && !k_IsCopy && !k_IsPlain)
                {
                    std::string message = "'";
                    message += k_Path;
                    message += "' is inferred from the type's parts; a type whose invariant makes "
                               "it safe anyway writes `impl unsafe ";
                    message += k_Path;
                    message += "` with a `///` comment stating that invariant";
                    if (k_IsReloadSafe)
                    {
                        return FailNonThrowing(source, "E0864", message, decl.m_InterfaceSpan);
                    }
                    auto d = DiagnosticRules::Error(source, DiagnosticRules::k_MarkerInferred, decl.m_InterfaceSpan,
                                                    std::move(message), "declare-marker",
                                                    "Remove the explicit marker and let the "
                                                    "compiler check the type's fields.");
                    if (decl.m_InterfaceSpan.m_Start < decl.m_InterfaceSpan.m_End &&
                        decl.m_InterfaceSpan.m_End <= source.m_Text.size())
                    {
                        d.m_Facts->m_Origin.push_back(
                            {"declaration", source.Locate(decl.m_InterfaceSpan), k_Path + " is inferred structurally"});
                    }
                    return RecordStop(source, std::move(d));
                }
                if ((k_IsCopy || k_IsPlain) && decl.m_UnsafeMarker)
                {
                    return FailNonThrowing(source, capCode,
                                           "'" + k_Path + "' is structurally checked and cannot be asserted unsafely",
                                           decl.m_Span);
                }
                const uint8_t k_KindId = k_Path == "Share"        ? 0
                                         : k_Path == "Transfer"   ? 1
                                         : k_Path == "ReloadSafe" ? 2
                                         : k_IsCopy               ? 3
                                                                  : 4;
                const std::string k_Target = decl.m_Target.m_Name.Str();
                Structure* structure = nullptr;
                Enumeration* enumeration = nullptr;
                Span ownerSpan;
                if (decl.m_Statement || !decl.m_Owner)
                {
                    for (auto& s : module.m_Structures)
                    {
                        if (s.m_Name == k_Target)
                        {
                            structure = &s;
                        }
                    }
                    for (auto& e : module.m_Enumerations)
                    {
                        if (e.m_Name == k_Target)
                        {
                            enumeration = &e;
                        }
                    }
                    if (decl.m_Target.m_Form != Type::Form::Named || (!structure && !enumeration))
                    {
                        const bool k_IsBuiltin = decl.m_Target.m_Form == Type::Form::Named && !decl.m_Target.m_Args &&
                                                 (decl.m_Target.Integer() || decl.m_Target.Floating() ||
                                                  k_Target == "bool" || k_Target == "char" || k_Target == "void");
                        if ((k_IsCopy || k_IsPlain) && !decl.m_Negated && k_IsBuiltin)
                        {
                            std::string msg = "'";
                            msg += k_Path;
                            msg += "' on primitive type '";
                            msg += k_Target;
                            msg += "' is built in and cannot be declared";
                            return FailNonThrowing(source, capCode, msg, decl.m_TargetSpan);
                        }
                        std::string message =
                            decl.m_Negated
                                ? "a capability opt-out `" + QualifierText(decl.m_Target) + " impl not " + k_Path + ";`"
                            : (k_IsCopy || k_IsPlain)
                                ? "a capability promise `" + QualifierText(decl.m_Target) + " impl " + k_Path + ";`"
                                : "a marker statement `" + QualifierText(decl.m_Target) + " impl unsafe " + k_Path +
                                      ";`";
                        message += " belongs in the module that declares the type";
                        return FailNonThrowing(source, "E0415", message, decl.m_TargetSpan);
                    }
                    ownerSpan = decl.m_TargetSpan;
                }
                else if (decl.m_OwnerEnumeration)
                {
                    enumeration = &module.m_Enumerations[*decl.m_Owner];
                    ownerSpan = enumeration->m_Span;
                }
                else
                {
                    structure = &module.m_Structures[*decl.m_Owner];
                    ownerSpan = structure->m_Span;
                }
                if ((k_IsCopy || k_IsPlain) && !decl.m_Negated)
                {
                    const bool k_IsPublic = structure ? structure->m_PublicSymbol : enumeration->m_PublicSymbol;
                    if (!k_IsPublic)
                    {
                        std::string msg = "'";
                        msg += k_Target;
                        msg += "' is private; `";
                        msg += k_Path;
                        msg += "` is inferred privately and only `pub` types declare `impl ";
                        msg += k_Path;
                        msg += '`';
                        return FailNonThrowing(source, capCode, msg, decl.m_Span);
                    }
                }
                if (!seen.insert({k_Target, k_KindId}).second)
                {
                    std::string message = "'";
                    message += k_Target;
                    message += "' already declares ";
                    message += k_Path;
                    message += "; at most one `";
                    message += decl.m_Negated        ? "impl not " + k_Path
                               : decl.m_UnsafeMarker ? "impl unsafe " + k_Path
                                                     : "impl " + k_Path;
                    message += "` per type (list or statement), and opt-in cannot conflict with "
                               "opt-out";
                    return FailNonThrowing(source, "E0418", message, decl.m_Span);
                }
                if (!decl.m_Negated && !k_IsCopy && !k_IsPlain && !DocCommentAbove(source.m_Text, ownerSpan.m_Start))
                {
                    std::string message = "`impl unsafe ";
                    message += k_Path;
                    message += "` on '";
                    message += k_Target;
                    message += "' needs a `///` comment directly above the ";
                    message += decl.m_Statement ? "statement" : "declaration";
                    message += " stating the invariant that makes it ";
                    message += k_Path;
                    if (k_IsReloadSafe)
                    {
                        return FailNonThrowing(source, "E0864", message, decl.m_Span);
                    }
                    auto d = DiagnosticRules::Error(source, DiagnosticRules::k_MarkerInvariant, decl.m_Span,
                                                    std::move(message), "assert-marker",
                                                    "Remove the assertion or document the reviewed invariant directly "
                                                    "above "
                                                    "it.");
                    d.m_Facts->m_Place = k_Target;
                    if (ownerSpan.m_Start < ownerSpan.m_End && ownerSpan.m_End <= source.m_Text.size())
                    {
                        d.m_Facts->m_Origin.push_back({"declaration", source.Locate(ownerSpan),
                                                       "the " + k_Path + " assertion requires an invariant here"});
                    }
                    return RecordStop(source, std::move(d));
                }
                const auto& generics = structure ? structure->m_Generics : enumeration->m_Generics;
                std::vector<uint8_t> needs;
                if (decl.m_Statement)
                {
                    const uint8_t k_NeedMode = decl.m_Negated ? 3 : k_IsCopy ? 1 : k_IsPlain ? 2 : 0;
                    SemaBailKind needsBail = SemaBailKind::None;
                    needs = MarkerNeeds(unit, decl, generics, k_NeedMode, needsBail);
                    if (needsBail != SemaBailKind::None)
                    {
                        return needsBail;
                    }
                }
                const auto k_ApplyTarget = [&](auto* item)
                {
                    if (decl.m_Negated)
                    {
                        if (k_KindId == 0)
                        {
                            item->m_NotShare = true;
                            item->m_NotShareSpan = decl.m_Span;
                        }
                        else if (k_KindId == 1)
                        {
                            item->m_NotTransfer = true;
                            item->m_NotTransferSpan = decl.m_Span;
                        }
                        else if (k_KindId == 2)
                        {
                            item->m_NotReloadSafe = true;
                            item->m_NotReloadSafeSpan = decl.m_Span;
                        }
                        else
                        {
                            item->m_NotCopy = true;
                            item->m_NotCopySpan = decl.m_Span;
                        }
                        return;
                    }
                    if (k_KindId == 0)
                    {
                        item->m_UnsafeShare = true;
                        item->m_ShareNeeds = std::move(needs);
                    }
                    else if (k_KindId == 1)
                    {
                        item->m_UnsafeTransfer = true;
                        item->m_TransferNeeds = std::move(needs);
                    }
                    else if (k_KindId == 2)
                    {
                        item->m_UnsafeReloadSafe = true;
                        item->m_ReloadSafeNeeds = std::move(needs);
                    }
                    else if (k_KindId == 3)
                    {
                        item->m_PromisedCopy = true;
                        item->m_PromisedCopySpan = decl.m_Span;
                        item->m_CopyNeeds = std::move(needs);
                    }
                    else
                    {
                        item->m_PromisedPlain = true;
                        item->m_PromisedPlainSpan = decl.m_Span;
                        item->m_PlainNeeds = std::move(needs);
                    }
                };
                if (structure)
                {
                    k_ApplyTarget(structure);
                }
                else
                {
                    k_ApplyTarget(enumeration);
                }
                return SemaBailKind::None;
            });
    }
}

} // namespace Agni
