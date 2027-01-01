#include "sema/types/Resolve.hpp"

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "analysis/ResolutionIndex.hpp"
#include "base/DepthLimits.hpp"
#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/BorrowTraits.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/TypeName.hpp"
#include "model/Unit.hpp"
#include "model/WideConstant.hpp"
#include "sema/AssociatedTypes.hpp"
#include "sema/body/Completion.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/Bounds.hpp"
#include "sema/generics/InstanceBorrows.hpp"
#include "sema/generics/InterfaceBounds.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/LookupDiagnostics.hpp"
#include "sema/ImportedSymbols.hpp"
#include "sema/MemberLookup.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/Deprecation.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/types/Aliases.hpp"
#include "sema/types/ArrayStorage.hpp"
#include "sema/types/CRepresentation.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/LanguageTypes.hpp"
#include "sema/types/LengthFolding.hpp"
#include "sema/types/ResolveAlias.hpp"
#include "sema/types/ResultPositions.hpp"
#include "sema/types/Simd.hpp"
#include "sema/types/TemplateResolution.hpp"
#include "sema/types/TypeLimits.hpp"
#include "sema/types/VoidResult.hpp"
#include "sema/Visibility.hpp"
#include "source/PackageSpelling.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"
#include "Target.hpp"

namespace Agni
{

// Diagnostics show both spellings of an aliased type (top level only): `Bytes
// (= u8[4])`.
auto DisplayWithAlias(const Program& program, const Type& type) -> std::string
{
    const auto k_Shown = DisplayDiagnosticType(program, type);
    return type.m_Spelling.Empty() ? k_Shown : type.m_Spelling + " (= " + k_Shown + ")";
}
namespace
{
auto LookupConcreteOwnerKey(Program& program, const Unit& unit, Module& home, const std::string& owner,
                            Module*& outHome, std::string& outLeaf) -> std::optional<std::string>
{
    const auto k_Dot = owner.rfind('.');
    if (k_Dot != std::string::npos)
    {
        auto [m, name] = ExactMember(program, unit, owner.substr(0, k_Dot), owner.substr(k_Dot + 1));
        if (!m)
        {
            return std::nullopt;
        }
        outHome = m;
        outLeaf = std::move(name);
    }
    else if (const auto k_Sym = FindImportedSymbol(unit, owner);
             k_Sym && (k_Sym->m_Kind == Unit::ImportedSymbol::Kind::Structure ||
                       k_Sym->m_Kind == Unit::ImportedSymbol::Kind::Enumeration ||
                       k_Sym->m_Kind == Unit::ImportedSymbol::Kind::Alias))
    {
        outHome = &program.m_Units[k_Sym->m_Unit]->m_Module;
        outLeaf = k_Sym->m_Name;
    }
    else
    {
        outHome = &home;
        outLeaf = owner;
    }
    for (const auto& s : outHome->m_Structures)
    {
        if (s.m_Name == outLeaf)
        {
            return outHome->m_Name + '.' + outLeaf;
        }
    }
    for (const auto& e : outHome->m_Enumerations)
    {
        if (e.m_Name == outLeaf)
        {
            return outHome->m_Name + '.' + outLeaf;
        }
    }
    if (outHome->m_AliasIndex)
    {
        if (const TypeAlias* al = FindAlias(*outHome, outLeaf); al && al->m_Generics.empty() && al->m_Resolved)
        {
            if (al->m_Resolved->m_Form == Type::Form::Named)
            {
                return al->m_Resolved->m_Name.Str();
            }
        }
    }
    if (k_Dot == std::string::npos)
    {
        const Type k_T{owner};
        if (k_T.Numeric() || k_T.Character() || owner == "bool" || owner == "StringView" || owner == "str")
        {
            outHome = nullptr;
            return owner;
        }
    }
    return std::nullopt;
}
auto TryResolveConcreteAssociatedType(Program& program, Unit& unit, Module& home, const std::string& member,
                                      const std::string& fullName, Source& src, Span span) -> std::optional<Type>
{
    const auto k_LastDot = member.rfind('.');
    if (k_LastDot == std::string::npos)
    {
        return std::nullopt;
    }
    const std::string k_Prefix = member.substr(0, k_LastDot);
    const std::string k_AssocName = member.substr(k_LastDot + 1);
    struct Candidate
    {
        std::string m_OwnerText;
        std::string m_OwnerKey;
        std::string m_OwnerLeaf;
        Module* m_OwnerHome = nullptr;
        const Interface* m_Iface = nullptr;
    };
    std::vector<Candidate> candidates;
    // Unqualified concrete owner: `Host::Op` / `mod::Host::Op`.
    {
        Module* ownerHome = nullptr;
        std::string ownerLeaf;
        if (const auto k_Key = LookupConcreteOwnerKey(program, unit, home, k_Prefix, ownerHome, ownerLeaf))
        {
            candidates.push_back({k_Prefix, *k_Key, std::move(ownerLeaf), ownerHome, nullptr});
        }
    }
    // Interface-qualified concrete owner: `Host::Iface::Op` / `Host::mod::Iface::Op`.
    for (size_t pos = k_Prefix.find('.'); pos != std::string::npos; pos = k_Prefix.find('.', pos + 1))
    {
        const std::string k_Owner = k_Prefix.substr(0, pos);
        const std::string k_IfaceText = k_Prefix.substr(pos + 1);
        Module* ownerHome = nullptr;
        std::string ownerLeaf;
        const auto k_Key = LookupConcreteOwnerKey(program, unit, home, k_Owner, ownerHome, ownerLeaf);
        const Interface* iface = k_Key ? FindWrittenInterface(program, unit, Type{k_IfaceText}) : nullptr;
        if (k_Key && iface)
        {
            candidates.push_back({k_Owner, *k_Key, std::move(ownerLeaf), ownerHome, iface});
        }
    }
    if (candidates.empty())
    {
        return std::nullopt;
    }
    std::vector<std::pair<std::string, Type>> matches;
    const auto k_AddMatch = [&](const std::string& ifaceLabel, const Type& resolved)
    {
        matches.emplace_back(ifaceLabel, resolved);
    };
    for (const auto& cand : candidates)
    {
        for (const auto& [k_MapKey, k_AssocMap] : program.m_AssociatedTypes)
        {
            if (cand.m_Iface && k_MapKey.first != cand.m_Iface)
            {
                continue;
            }
            if (k_MapKey.second != cand.m_OwnerKey)
            {
                continue;
            }
            if (const auto k_Found = k_AssocMap.find(k_AssocName); k_Found != k_AssocMap.end())
            {
                k_AddMatch(k_MapKey.first ? k_MapKey.first->m_Name : "", k_Found->second);
            }
        }
        if (!matches.empty())
        {
            continue;
        }
        // Fallback before Registration finishes populating m_AssociatedTypes.
        const auto k_ScanModule = [&](Module* mod)
        {
            if (!mod)
            {
                return;
            }
            for (const auto& def : mod->m_AssociatedDefinitions)
            {
                if (def.m_Poisoned || def.m_Name != k_AssocName)
                {
                    continue;
                }
                const bool k_OwnerMatches = def.m_Owner.m_Name == cand.m_OwnerLeaf ||
                                            def.m_Owner.m_Name == cand.m_OwnerText ||
                                            def.m_Owner.m_Name == cand.m_OwnerKey;
                if (!k_OwnerMatches)
                {
                    continue;
                }
                if (cand.m_Iface)
                {
                    if (!def.m_Interface)
                    {
                        continue;
                    }
                    Unit* defUnit = FindDeclaringUnit(program, *mod);
                    if (!defUnit || FindWrittenInterface(program, *defUnit, *def.m_Interface) != cand.m_Iface)
                    {
                        continue;
                    }
                }
                if (def.m_Resolved)
                {
                    k_AddMatch(def.m_Interface ? def.m_Interface->m_Name.Str() : "", *def.m_Resolved);
                }
                else if (def.m_Type.m_Form != Type::Form::Named || def.m_Type.m_Name != fullName)
                {
                    if (Unit* defUnit = FindDeclaringUnit(program, *mod))
                    {
                        const Type k_Res = ResolveType(program, *defUnit, def.m_Type, def.m_Span);
                        if (!HasThreadBail())
                        {
                            k_AddMatch(def.m_Interface ? def.m_Interface->m_Name.Str() : "", k_Res);
                        }
                    }
                }
            }
            for (const auto& rec : mod->m_StatementRecords)
            {
                if (rec.m_Poisoned)
                {
                    continue;
                }
                const bool k_TargetMatches = rec.m_Target.m_Name == cand.m_OwnerLeaf ||
                                             rec.m_Target.m_Name == cand.m_OwnerText ||
                                             rec.m_Target.m_Name == cand.m_OwnerKey ||
                                             (rec.m_ResolvedTarget && rec.m_ResolvedTarget->m_Name == cand.m_OwnerKey);
                if (!k_TargetMatches)
                {
                    continue;
                }
                if (cand.m_Iface)
                {
                    Unit* recUnit = FindDeclaringUnit(program, *mod);
                    if (!recUnit || FindWrittenInterface(program, *recUnit, rec.m_InterfaceType) != cand.m_Iface)
                    {
                        continue;
                    }
                }
                for (const auto& at : rec.m_Types)
                {
                    if (at.m_Name != k_AssocName)
                    {
                        continue;
                    }
                    if (at.m_Resolved)
                    {
                        k_AddMatch(rec.m_InterfaceType.m_Name.Str(), *at.m_Resolved);
                    }
                    else if (at.m_Type && (at.m_Type->m_Form != Type::Form::Named || at.m_Type->m_Name != fullName))
                    {
                        if (Unit* recUnit = FindDeclaringUnit(program, *mod))
                        {
                            const Type k_Res = ResolveType(program, *recUnit, *at.m_Type, at.m_Span);
                            if (!HasThreadBail())
                            {
                                k_AddMatch(rec.m_InterfaceType.m_Name.Str(), k_Res);
                            }
                        }
                    }
                }
            }
        };
        k_ScanModule(cand.m_OwnerHome);
        if (cand.m_OwnerHome != &unit.m_Module)
        {
            k_ScanModule(&unit.m_Module);
        }
    }
    if (matches.empty())
    {
        return std::nullopt;
    }
    std::ranges::sort(matches,
                      [](const auto& a, const auto& b)
                      {
                          return a.first < b.first;
                      });
    Type first = matches.front().second;
    for (size_t i = 1; i < matches.size(); ++i)
    {
        if (matches[i].second != first)
        {
            std::string message = "associated type '";
            message += k_AssocName;
            message += "' on '";
            message += k_Prefix;
            message += "' is ambiguous across multiple conformances; qualify as '";
            message += candidates.front().m_OwnerText;
            message += "::Interface::";
            message += k_AssocName;
            message += '\'';
            RecordThreadStop(src, "E0416", std::move(message), span);
            return std::nullopt;
        }
    }
    return first;
}
auto ResolveTypeShape(Program& program, Unit& unit, const Type& type, Span span, const LocalNames* locals) -> Type
{
    Source* srcPtr = ActiveUnitSource(unit);
    if (!srcPtr)
    {
        return Type{};
    }
    auto& src = *srcPtr;
    if (type.m_ShareQualified)
    {
        RecordThreadStop(src, "E0102", "'(Interface + Share)' is only valid directly under '&'", span);
        return Type{};
    }
    if (type.FnPointer())
    {
        // R4d d2 (spec 11 Function pointers): a thin `ptr` to code with this
        // signature.
        std::vector<Type> params;
        for (const auto& param : *type.m_Params)
        {
            auto resolved = ResolveType(program, unit, param, span, locals);
            if (HasThreadBail())
            {
                return Type{};
            }
            if (resolved.m_Name == "void")
            {
                VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::FunctionParameter);
                return Type{};
            }
            params.push_back(std::move(resolved));
        }
        auto result = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (type.CFnPointer())
        {
            // R6a.7: the parts of a C pointer cross the C boundary (R6a.1 / R6a.6
            // rule). `spelled` is the written part: native `bool` is refused,
            // `c_bool` (which resolves to bool) is the C one, as in an `export C fn`
            // signature.
            const auto k_CPart = [&](const Type& t, const Type& spelled, bool isResult)
            {
                const bool k_NativeBool = SpellsNativeBool(program, unit, spelled);
                const bool k_Scalar =
                    t.m_Form == Type::Form::Named && !t.Character() && t.Bits() != 0 && t.Bits() <= 64 && !k_NativeBool;
                if (k_Scalar || t.Pointer() || t.CFnPointer() || t.NullNiche() || CRecord(program, t) ||
                    IsCDistinctValue(program, t) || (t.m_Form == Type::Form::Named && t.Integer() && t.Bits() == 128) ||
                    (isResult && t.m_Form == Type::Form::Named && t.m_Name == "void"))
                {
                    return;
                }
                if (t.IsTupleType())
                {
                    RecordThreadStop(src, "E0609",
                                     "tuple type '" + DisplayDiagnosticType(program, t) +
                                         "' cannot be exposed in a C function pointer type; "
                                         "use a `c struct`",
                                     span);
                    return;
                }
                RecordThreadStop(src, "E0609",
                                 "native type '" + DisplayName(t.m_Name.Str()) +
                                     "' cannot be exposed in a C function pointer type; use "
                                     "C scalars, raw pointers or c struct",
                                 span);
            };
            for (size_t i = 0; i < params.size(); ++i)
            {
                k_CPart(params[i], (*type.m_Params)[i], false);
                if (HasThreadBail())
                {
                    return Type{};
                }
            }
            k_CPart(result, *type.m_Element, true);
            if (HasThreadBail())
            {
                return Type{};
            }
            if (CheckCallingConventionNonThrowing(program, src, type.FnAbi(), span) != ThreadBailKind::None ||
                HasThreadBail())
            {
                return Type{};
            }
        }
        auto made = Type::FunctionPointer(std::move(params), std::move(result), type.CFnPointer(), type.CVariadic(),
                                          type.FnAbi());
        const auto k_Mentions = [](const auto& self, const Type& t) -> bool
        {
            if (t.m_Form == Type::Form::Parameter || (t.m_Traits && t.m_Traits->m_Parametric))
            {
                return true;
            }
            if (t.m_Params)
            {
                for (const auto& p : *t.m_Params)
                {
                    if (self(self, p))
                    {
                        return true;
                    }
                }
            }
            return (t.m_Element && self(self, *t.m_Element)) || (t.m_Error && self(self, *t.m_Error));
        };
        // RF2.d.2 (F-035): a signature over generic params (`fn(&mut Boxed<T>)`) is
        // substituted per instance (substitute / unify / the instantiator map
        // params via map_signature); an `extern C fn(T)` stays E0901: its C type
        // check needs concrete parts.
        if (made.CFnPointer() && k_Mentions(k_Mentions, made))
        {
            RecordThreadStop(src, "E0901",
                             "C function pointer types over generic "
                             "parameters are not implemented",
                             span);
            return Type{};
        }
        if (made.m_Element->ContainsBorrow())
        {
            RecordThreadStop(src, "E0901",
                             "a function pointer returning a borrow is not implemented; call it directly or handle the "
                             "value with `match`",
                             span);
            return Type{};
        }
        return made;
    }
    if (type.m_Form == Type::Form::Named && type.m_Args && SimdTemplate(program, unit, type.m_Name.Str()))
    {
        // H7.3 (spec SIMD rule 1): compiler-known, no import (like Slice / Result;
        // D907).
        const auto& written = *type.m_Args;
        if (written.size() != 2 || written[0].m_Value || !written[1].m_Value)
        {
            RecordThreadStop(src, "E0102", "Simd takes a lane type and a lane count: Simd<T, N>", span);
            return Type{};
        }
        const auto k_Lane = ResolveType(program, unit, written[0].m_Type, written[0].m_Span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        Wide lanes = 0;
        {
            const PlaceholderScope k_PlaceholderScope;
            lanes = FoldLengthValue(program, unit, *written[1].m_Value, locals);
        }
        if (HasThreadBail())
        {
            return Type{};
        }
        return SimdType(src, k_Lane, lanes, written[1].m_Span);
    }
    if (type.m_Form == Type::Form::Named && !type.m_Args)
    {
        if (const auto k_Alias = SimdAlias(type.m_Name.Str());
            k_Alias && !ShadowsSimd(program, unit, type.m_Name.Str()))
        {
            return Type::SimdOf(CanonicalType(k_Alias->first), k_Alias->second);
        }
    }
    if (type.m_Args)
    {
        return ResolveTemplateType(program, unit, type, span, locals);
    }
    if (type.m_Form == Type::Form::Tuple)
    {
        std::vector<Type> resolved;
        resolved.reserve(type.m_Params ? type.m_Params->size() : 0);
        if (type.m_Params)
        {
            for (const auto& elem : *type.m_Params)
            {
                auto part = ResolveType(program, unit, elem, span, locals);
                if (HasThreadBail())
                {
                    return Type{};
                }
                if (part.m_Name == "void")
                {
                    VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::TupleElement);
                    return Type{};
                }
                resolved.push_back(std::move(part));
            }
        }
        return MakeTuple(program, &unit, std::move(resolved), span);
    }
    if (type.m_Form == Type::Form::Result)
    {
        auto value = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        auto error = ResolveType(program, unit, *type.m_Error, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (error.m_Name == "void")
        {
            VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::ResultError);
            return Type{};
        }
        const auto k_Result = Type::Result(std::move(value), std::move(error));
        return ResolveResultShape(program, unit, k_Result, span);
    }
    if (type.m_Form == Type::Form::Array)
    {
        auto element = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (element.m_Name == "void")
        {
            VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::ArrayElement);
            return Type{};
        }
        // PF1.b (D1036): arrays and slices of borrowed elements (`StringView[N]`,
        // `Slice<StringView>`) are values whose loans are the join of their
        // elements' loans; the borrow checker treats the array level as transparent
        // (history.md#r4-rhift-spec-notes
        // `## PF1.b`).
        if (type.m_Length == Type::k_Unsized)
        {
            return Type::Array(std::move(element), Type::k_Unsized);
        }
        // Parsed lengths carry an expression; internally composed array types are
        // resolved.
        return type.m_LengthExpr ? ResolveArrayType(program, unit, std::move(element), *type.m_LengthExpr, locals)
                                 : Type::Array(std::move(element), type.m_Length);
    }
    if (type.m_Form == Type::Form::Optional)
    {
        auto element = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (element.m_Name == "void")
        {
            VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::OptionalPayload);
            return Type{};
        }
        return Type::Compose(Type::Form::Optional, std::move(element));
    }
    if (type.FnInterface())
    {
        RecordThreadStop(src, "E0901",
                         "a closure type " + DisplayWithAlias(program, type) +
                             " is only usable behind `&` / `&mut` / `own`; for static "
                             "dispatch write a bound `<F: Fn(..)>`",
                         span);
        return Type{};
    }
    if ((type.Reference() || type.m_Form == Type::Form::Owner) && type.m_Element->FnInterface())
    {
        // R4d d3 slice 3 (D748): `&Fn(A): R` / `&mut FnMut(A): R`, a fat {env,
        // vtable} reference; the signature resolves (and is refused) like a `fn(A):
        // R` pointer's. d4 slice 3 (D753): `own Fn(..)` / `own FnMut(..)` / `own
        // FnOnce(..)` own the env.
        const std::string& spelled = type.m_Element->m_Name.Str();
        const std::string k_Kind = spelled.substr(0, spelled.find('('));
        if (k_Kind == "FnOnce" && type.m_Form == Type::Form::SharedReference)
        {
            RecordThreadStop(src, "E0901",
                             "`&FnOnce(..)` is not implemented (FnOnce consumes its closure: "
                             "take `&mut FnOnce(..)` or `own FnOnce(..)`)",
                             span);
            return Type{};
        }
        const bool k_Transfer = type.m_Element->FnInterfaceTransfer();
        std::string tail = spelled.substr(k_Kind.size());
        if (k_Transfer)
        {
            constexpr std::string_view k_Suffix = "+Transfer";
            if (tail.ends_with(k_Suffix))
            {
                tail.resize(tail.size() - k_Suffix.size());
            }
        }
        Type pointer = *type.m_Element;
        pointer.m_Form = Type::Form::FnPointer;
        pointer.m_Name = "fn" + tail;
        auto resolved = ResolveType(program, unit, pointer, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (!resolved.FnPointer())
        {
            return resolved;
        }
        return Type::Compose(type.m_Form,
                             Type::FnInterfaceType(k_Kind, *resolved.m_Params, *resolved.m_Element, k_Transfer));
    }
    if (type.Reference())
    {
        const bool k_ShareQual = type.m_Element && type.m_Element->m_ShareQualified;
        if (k_ShareQual && type.m_Form != Type::Form::SharedReference)
        {
            RecordThreadStop(
                src, "E0102",
                "'&mut (Interface + Share)' is not allowed; only shared interface references can carry '+ Share'",
                span);
            return Type{};
        }
        // R4d d1 (spec 11 Object safety): `&I` / `&mut I` naming an interface is a
        // fat interface reference; a generic interface (`&I<A>`) is not
        // dispatchable yet.
        if (const auto* interface = ReferenceInterface(program, unit, *type.m_Element, span))
        {
            Type referent(TypeName(interface->m_ModuleName + '.' + interface->m_Name));
            referent.m_Form = Type::Form::Interface;
            referent.m_ShareQualified = k_ShareQual;
            return Type::Compose(type.m_Form, std::move(referent));
        }
        if (HasThreadBail())
        {
            return Type{};
        }
        if (k_ShareQual)
        {
            RecordThreadStop(src, "E0102", "'+ Share' requires an interface name directly under '&'", span);
            return Type{};
        }
        auto element = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (element.m_Name == "void")
        {
            VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::ReferencePayload);
            return Type{};
        }
        // R4b b7 (D745) + DF.3b slice 3 (D765, spec 6): a reference to any
        // borrow-carrying value (`& &T`, `&Slice<T>`, `&mut &T`, a ref struct)
        // carries two-level loans; a borrow stored through `&mut` must carry the
        // loans the referent already holds there (DF.2, D128; K8 E0204 in
        // src/borrow).
        return Type::Compose(type.m_Form, std::move(element));
    }
    if (type.Pointer())
    {
        // `void*` / `const void*` are opaque pointers; any pointee is allowed
        // (H2.1a), a `c opaque` one too (only here: R6a.7 slice 3).
        ActiveOpaquePointee(program) = true;
        auto element = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        return Type::Compose(type.m_Form, std::move(element));
    }
    if (type.m_Form == Type::Form::Owner)
    {
        if (type.m_Element && type.m_Element->m_ShareQualified)
        {
            RecordThreadStop(
                src, "E0102",
                "'own (Interface + Share)' is not allowed; only shared interface references can carry '+ Share'", span);
            return Type{};
        }
        if (const auto* interface = ReferenceInterface(program, unit, *type.m_Element, span))
        {
            Type referent(TypeName(interface->m_ModuleName + '.' + interface->m_Name));
            referent.m_Form = Type::Form::Interface;
            return Type::Compose(Type::Form::Owner, std::move(referent));
        }
        if (HasThreadBail())
        {
            return Type{};
        }
        auto element = ResolveType(program, unit, *type.m_Element, span, locals);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (element.ContainsRefStruct())
        {
            RecordThreadStop(src, DiagnosticRules::Error(src, DiagnosticRules::k_StorageOwnedRefStruct, span,
                                                         "a ref struct cannot be placed in owned storage" +
                                                             BorrowedInstanceNote(program, element),
                                                         "declare-owner",
                                                         "Store an owned value and borrow it locally when needed."));
            return Type{};
        }
        if (StoresBorrow(element))
        {
            RecordThreadStop(src,
                             DiagnosticRules::Error(src, DiagnosticRules::k_StorageOwnedBorrow, span,
                                                    "owned storage cannot contain borrowed references", "declare-owner",
                                                    "Store an owned value and borrow it locally when needed."));
            return Type{};
        }
        if (element.m_Name == "void")
        {
            VoidResultUse::Fail(program, src, span, ValueRequirement::Kind::OwnerPayload);
            return Type{};
        }
        return Type::Compose(Type::Form::Owner, std::move(element));
    }
    if (type.Bits() || type.m_Name == "void")
    {
        return CanonicalType(type.m_Name);
    }
    if (type.m_Form == Type::Form::Named && program.m_Target)
    {
        // R6a.1 (spec 14): a target C scalar is its fixed-width type on this target
        // (the spelling stays for display); `c_bool` is bool inside Agni, distinct
        // only in C signatures (E0609 refuses a written native `bool` there).
        if (const char* fixed = CScalarType(*program.m_Target, type.m_Name.Str()))
        {
            auto made = CanonicalType(fixed);
            made.m_Spelling = type.m_Name.Str();
            return made;
        }
    }
    if (type.m_Form == Type::Form::Named && type.m_Name == "never")
    {
        RecordThreadStop(src, "E0102", "`never` is valid only as a function result type", span);
        return Type{};
    }
    if (const auto k_Builtin = unit.m_BuiltinTypes.find(type.m_Name.Str()); k_Builtin != unit.m_BuiltinTypes.end())
    {
        // D780 / SA.5: an imported lang item is its struct (traits included).
        return LangItemType(program, k_Builtin->second, src, span);
    }
    if (type.m_Name.Find('.') != std::string::npos)
    {
        // Written public paths and resolved leaf paths select the same role.
        for (const auto& [k_Path, k_Id] :
             {std::pair{Type::k_StringViewPath, LangItem::StringView}, std::pair{Type::k_CstrPath, LangItem::CStr},
              std::pair{Type::k_WstrPath, LangItem::WStr}})
        {
            if (type.m_Name == k_Path || type.m_Name == LangItemSpec(k_Id).m_Path)
            {
                return LangItemType(program, k_Id, src, span);
            }
        }
    }
    if (const auto* activeParams = ActiveTypeParameters(program);
        activeParams && type.m_Name.Find('.') == std::string::npos)
    {
        for (const auto& parameter : *activeParams)
        {
            if (parameter.m_Name == type.m_Name && !parameter.m_ConstType)
            {
                return parameter.m_Type;
            }
        }
    }
    if (const auto* activeParams = ActiveTypeParameters(program); activeParams && type.m_Form == Type::Form::Named)
    {
        // R4c c5 slice 2 (D475): `T.Name` = associated type Name of a bound of T,
        // an opaque projection leaf until an instance substitutes T
        // (project_associated).
        const std::string k_Spelled = type.m_Name.Str();
        const auto k_Dot = k_Spelled.find('.');
        for (const auto& parameter : *activeParams)
        {
            if (k_Dot == std::string::npos || parameter.m_Name != k_Spelled.substr(0, k_Dot) || parameter.m_ConstType)
            {
                continue;
            }
            const auto k_Name = k_Spelled.substr(k_Dot + 1);
            bool declared = false;
            bool borrows = false;
            bool copies = false; // RF2.d.7 (F-049): `type Name: Copy;`
            bool plainProj = false;
            bool shareProj = false;
            bool transferProj = false;
            bool reloadSafeProj = false;
            for (const auto& [k_Owner, k_Interface] : parameter.m_Interfaces)
            {
                for (const auto& a : k_Interface->m_Types)
                {
                    if (a.m_Name != k_Name)
                    {
                        continue;
                    }
                    declared = true;
                    borrows = borrows || a.m_Ref;
                    copies = copies || AssociatedCopies(a);
                    if (k_Owner)
                    {
                        if (const auto* b = AssociatedTypeBound(program, *k_Owner, a))
                        {
                            plainProj = plainProj || b->m_PlainBound;
                            shareProj = shareProj || b->m_ShareBound;
                            transferProj = transferProj || b->m_TransferBound;
                            reloadSafeProj = reloadSafeProj || b->m_ReloadSafeBound;
                        }
                        if (HasThreadBail())
                        {
                            return Type{};
                        }
                    }
                }
                if (!declared && k_Name.ends_with(".Op"))
                {
                    const auto k_Method = std::string_view(k_Name).substr(0, k_Name.size() - 3);
                    for (const auto& r : k_Interface->m_Requirements)
                    {
                        if (r.m_Name == k_Method && r.m_AsyncFunction)
                        {
                            declared = true;
                            const bool k_ReceiverBorrows =
                                parameter.m_Type.BorrowParameter() ||
                                (parameter.m_Type.m_Form != Type::Form::Parameter && parameter.m_Type.ContainsBorrow());
                            borrows = borrows ||
                                      AsyncRequirementBorrows(program, k_Owner, *k_Interface, r, k_ReceiverBorrows);
                            break;
                        }
                    }
                }
            }
            for (const auto& q : parameter.m_Projections)
            {
                if (q.m_Name == k_Spelled)
                {
                    plainProj = plainProj || q.m_PlainBound;
                    shareProj = shareProj || q.m_ShareBound;
                    transferProj = transferProj || q.m_TransferBound;
                    reloadSafeProj = reloadSafeProj || q.m_ReloadSafeBound;
                }
            }
            if (declared && parameter.m_Type.m_Form != Type::Form::Parameter)
            {
                // RF2.d.2 (F-030): an instance's field `B.Device` with B bound to its
                // argument (instantiate binds the template's params to the args): the
                // argument's type.
                return ProjectAssociated(program, parameter, parameter.m_Type,
                                         ProjectionType(Type{parameter.m_Name}, k_Name, borrows, copies, plainProj,
                                                        shareProj, transferProj, reloadSafeProj));
            }
            if (!declared)
            {
                std::string message = "type parameter '" + parameter.m_Name;
                message += "' has no associated type '";
                message += k_Name;
                message += "': no interface in its bounds declares `type ";
                message += k_Name;
                message += ";`";
                RecordThreadStop(src, "E0100", message, span);
                return Type{};
            }
            if (k_Name == "Output" && std::ranges::any_of(parameter.m_Interfaces,
                                                          [&](const auto& i)
                                                          {
                                                              return OutputIsSelf(program, i.second);
                                                          }))
            {
                return parameter.m_Type; // D740: `T.Output` of an operator bound is T
            }
            return ProjectionType(parameter.m_Type, k_Name, borrows, copies, plainProj, shareProj, transferProj,
                                  reloadSafeProj);
        }
    }
    Module* target = &unit.m_Module;
    std::string member = type.m_Name;
    if (auto selected = FindModuleMember(program, unit, member))
    {
        target = selected->first;
        member = selected->second;
        if (unit.m_Module.m_LanguageMode == LanguageMode::Beta2026 && member.find('.') != std::string::npos)
        {
            if (auto resolvedAssoc =
                    TryResolveConcreteAssociatedType(program, unit, *target, member, type.m_Name.Str(), src, span))
            {
                return *resolvedAssoc;
            }
            if (HasThreadBail())
            {
                return Type{};
            }
        }
    }
    else if (member.find('.') != std::string::npos)
    {
        if (unit.m_Module.m_LanguageMode == LanguageMode::Beta2026)
        {
            if (auto resolvedAssoc =
                    TryResolveConcreteAssociatedType(program, unit, *target, member, type.m_Name.Str(), src, span))
            {
                return *resolvedAssoc;
            }
            if (HasThreadBail())
            {
                return Type{};
            }
        }
        RecordThreadStop(
            src, "E0110",
            "unknown module qualification '" + member + "'; '::' selects modules and '.' selects type members", span);
        return Type{};
    }
    if (TypeAlias* foundAlias = FindAlias(*target, member))
    {
        TypeAlias& alias = *foundAlias;
        // Poison gates checking only: an editor lookup still reaches a resolved
        // target (D224).
        if (alias.m_Poisoned && !(program.m_Navigating && alias.m_Resolved))
        {
            RecordThreadPoisoned();
            return Type{};
        }
        if (!alias.m_Generics.empty())
        {
            // A generic alias expands per use (instantiate_type); its parametric
            // template target is no type of its own.
            if (program.m_Navigating)
            {
                RecordThreadPoisoned();
                return Type{};
            }
            RecordThreadStop(src, "E0102", "generic type alias '" + type.m_Name.Str() + "' needs type arguments", span);
            return Type{};
        }
        if (target != &unit.m_Module && !alias.m_PublicSymbol)
        {
            RecordThreadStop(src, DiagnosticRules::WithSubject(
                                      src, "E0111",
                                      "type alias '" + type.m_Name + "' is private to module " + target->m_Name, span,
                                      PrivateDeclaration{target->m_Name, alias.m_Name, alias.m_Span}));
            return Type{};
        }
        RequireVisibleMember(program, unit, *target, member, type.m_Name.Str(), span);
        if (HasThreadBail())
        {
            return Type{};
        }
        if (!alias.m_Resolved)
        {
            // Navigation reads checker state only: resolving here would report into
            // the alias's unit and poison or level it outside checking. Checking that
            // stopped before the alias resolved leaves the path blank.
            if (program.m_Navigating)
            {
                RecordThreadPoisoned();
                return Type{};
            }
            ResolveAlias(program, OwnerUnit(program, *target), alias);
            if (HasThreadBail() || !alias.m_Resolved)
            {
                return Type{};
            }
        }
        if (const auto& owner = OwnerUnit(program, *target); owner.m_Source)
        {
            Annotations::DeprecationInfo info;
            if (Annotations::ParseLeadingDeprecation(owner.m_Source->m_Text, alias.m_Span.m_Start, alias.m_Span.m_End,
                                                     info))
            {
                EmitDeprecationWarning(program, unit, src, span, alias.m_Name, info, &alias);
            }
        }
        const DeprecatedSuppressGuard k_DepGuard(true);
        ActiveAliasLevel(program) = std::max(ActiveAliasLevel(program), alias.m_Level);
        if (ActiveTypeNesting(program) + alias.m_Depth > GetDepthLimits().m_Type)
        {
            RecordThreadStop(src, "E0002", TypeNestingMessage(), span);
            return Type{};
        }
        if (ActiveAliasTargetsResolving(program) == 0)
        {
            SpendResultPositions(program, src, alias.m_ResultPositions);
        }
        if (ActiveAliasResultPositions(program) > program.m_AliasResultBudget)
        {
            RecordThreadStop(src, "E0002",
                             "type alias uses expand to more nested result positions than one "
                             "per source byte (at least 4 Mi); results are tracked per position",
                             span);
            return Type{};
        }
        auto resolved = *alias.m_Resolved;
        resolved.m_Spelling = type.m_Name;
        return resolved;
    }
    RequireVisibleMember(program, unit, *target, member, type.m_Name.Str(), span);
    if (HasThreadBail())
    {
        return Type{};
    }
    const auto k_Found = program.m_Structures->find(target->m_Name + "." + member);
    const auto k_Enumeration = program.m_Enumerations->find(target->m_Name + "." + member);
    if (k_Enumeration != program.m_Enumerations->end())
    {
        if (target != &unit.m_Module && !k_Enumeration->second->m_PublicSymbol)
        {
            RecordThreadStop(
                src,
                DiagnosticRules::WithSubject(
                    src, "E0111", "type '" + type.m_Name + "' is private to module " + target->m_Name, span,
                    PrivateDeclaration{target->m_Name, k_Enumeration->second->m_Name, k_Enumeration->second->m_Span}));
            return Type{};
        }
        if (k_Enumeration->second->m_Poisoned && !program.m_Navigating)
        {
            RecordThreadPoisoned();
            return Type{};
        }
        if (!k_Enumeration->second->m_Generics.empty() && !program.m_Navigating)
        {
            RecordThreadStop(src, "E0102", "generic enum '" + type.m_Name + "' needs type arguments", span);
            return Type{};
        }
        {
            const Enumeration& base =
                k_Enumeration->second->m_InstanceOf ? *k_Enumeration->second->m_InstanceOf : *k_Enumeration->second;
            if (const auto k_Info = FindDeprecation(base.m_Annotations))
            {
                EmitDeprecationWarning(program, unit, src, span, base.m_Name, *k_Info, &base);
            }
        }
        return k_Enumeration->second->m_Type;
    }
    if (k_Found == program.m_Structures->end())
    {
        if (StringImportName(member))
        {
            // Legacy text names the member even for a qualified type. Adding
            // an unqualified import cannot repair a qualified use.
            FailLookup(program, unit, member, span, MissingLookup::Type, type.m_Name.Str());
            return Type{};
        }
        if (auto* probe = OpenProbe(program, unit, type.m_Name.Str()))
        {
            probe->m_Kind = CompletionProbe::Kind::Type;
            if (type.m_Name.Find('.') != std::string::npos)
            {
                probe->m_Module = target->m_Name;
            }
        }
        for (const auto& interface : target->m_Interfaces)
        {
            if (interface.m_Name == member)
            {
                // Spec 11: `&I` / `&mut I` dispatch dynamically (R4d d1); an owned
                // interface object is not implemented.
                RecordThreadStop(src, "E0901",
                                 "interface '" + type.m_Name +
                                     "' used as an owned value type is not implemented; "
                                     "borrow it as `&" +
                                     type.m_Name + "` or use a generic bound `T: " + type.m_Name + "`",
                                 span);
                return Type{};
            }
        }
        FailLookup(program, unit, type.m_Name.Str(), span, MissingLookup::Type);
        return Type{};
    }
    if (target != &unit.m_Module && !k_Found->second->m_PublicSymbol)
    {
        RecordThreadStop(src,
                         DiagnosticRules::WithSubject(
                             src, "E0111", "type '" + type.m_Name + "' is private to module " + target->m_Name, span,
                             PrivateDeclaration{target->m_Name, k_Found->second->m_Name, k_Found->second->m_Span}));
        return Type{};
    }
    if (k_Found->second->m_Poisoned && !program.m_Navigating)
    {
        RecordThreadPoisoned();
        return Type{};
    }
    if (!k_Found->second->m_Generics.empty() && !program.m_Navigating)
    {
        RecordThreadStop(src, "E0102", "generic struct '" + type.m_Name + "' needs type arguments", span);
        return Type{};
    }
    {
        const Structure& base = k_Found->second->m_InstanceOf ? *k_Found->second->m_InstanceOf : *k_Found->second;
        if (const auto k_Info = FindDeprecation(base.m_Annotations))
        {
            EmitDeprecationWarning(program, unit, src, span, base.m_Name, *k_Info, &base);
        }
    }
    return k_Found->second->m_Type;
}

} // namespace

// Once nominal traits are final, every resolved type (including optional/result
// wrappers) is checked against array element rules and the prototype value-size
// bound.
auto ResolveType(Program& program, Unit& unit, const Type& type, Span span, const LocalNames* locals) -> Type
{
    Source* srcPtr = ActiveUnitSource(unit);
    if (!srcPtr)
    {
        return Type{};
    }
    auto& src = *srcPtr;
    const bool k_Pointee = std::exchange(ActiveOpaquePointee(program), false);
    if (ActiveTypeNesting(program) >= GetDepthLimits().m_Type)
    {
        RecordThreadStop(src, "E0002", TypeNestingMessage(), span);
        return Type{};
    }
    const struct Nesting
    {
        size_t& m_Depth;
        explicit Nesting(size_t& value) : m_Depth(++value)
        {
        }
        Nesting(const Nesting&) = delete;
        auto operator=(const Nesting&) -> Nesting& = delete;
        ~Nesting()
        {
            --m_Depth;
        }
    } k_Nesting{ActiveTypeNesting(program)};
    auto resolved = ResolveTypeShape(program, unit, type, span, locals);
    if (HasThreadBail())
    {
        return Type{};
    }
    if (!k_Pointee && resolved.m_Form == Type::Form::Named && !resolved.m_Args)
    {
        // R6a.7 slice 3 (spec 14): a `c opaque` type has no size or value; only
        // `N*`.
        if (const auto k_Found = program.m_Structures->find(resolved.m_Name);
            k_Found != program.m_Structures->end() && k_Found->second->m_COpaque)
        {
            RecordThreadStop(src, "E0607",
                             "c opaque type '" + k_Found->second->m_Name +
                                 "' has no size or value; use it behind a pointer ('" + k_Found->second->m_Name + "*')",
                             span);
            return Type{};
        }
    }
    if (TypeNamesSpent(program) > program.m_TypeNameBudget)
    {
        RecordThreadStop(src, "E0002",
                         "distinct type names exceed " + std::to_string(Program::k_TypeNameBytesPerSourceByte) +
                             " bytes per source byte (at least 64 MiB); type aliases expand "
                             "into names that spell the whole type",
                         span);
        return Type{};
    }
    // Navigation only names the type: storage rules are checking's (a poisoned
    // type has no layout to check them against).
    if (program.m_TraitsFinal && !program.m_Navigating)
    {
        if (ActiveInstanceNesting(program) > 0)
        {
            // A field of an instance being made: its layout (and `own L<T>?` reaches
            // the pointee's) is not measured yet, SettlePendingInstances checks it.
            ActiveDeferredStorage(program).push_back({resolved, span, &unit, UninitLinearArrayScope::Enabled()});
            return resolved;
        }
        ValidateArrayStorage(program, src, resolved, span);
        if (HasThreadBail())
        {
            return Type{};
        }
        // One charge per spelled use: the outermost frame, not inside an alias
        // target.
        if (ActiveTypeNesting(program) == 1 && ActiveAliasTargetsResolving(program) == 0)
        {
            ChargeNominalResults(program, src, resolved, span);
            if (HasThreadBail())
            {
                return Type{};
            }
        }
    }
    return resolved;
}

} // namespace Agni
