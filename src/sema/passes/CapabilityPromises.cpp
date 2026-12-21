#include "sema/passes/CapabilityPromises.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/BoundDiagnostics.hpp"
#include "sema/generics/ParameterLookup.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/PlainBounds.hpp"
#include "sema/generics/SettleInstances.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/types/NominalLayout.hpp"
#include "sema/types/PromisePadding.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto ParamAssumedCopy(const std::vector<GenericParam>& generics, const std::vector<uint8_t>& needs,
                      std::string_view name) -> bool
{
    size_t idx = 0;
    if (const auto* p = FindTemplateParam(generics, name, &idx))
    {
        return p->m_CopyBound || p->m_PlainBound ||
               (idx < needs.size() &&
                (static_cast<unsigned>(needs[idx]) &
                 (static_cast<unsigned>(k_MarkerNeedCopy) | static_cast<unsigned>(k_MarkerNeedPlain))) != 0U);
    }
    for (const auto& p : generics)
    {
        for (const auto& q : p.m_Projections)
        {
            if (q.m_Name == name)
            {
                return q.m_CopyBound || q.m_PlainBound;
            }
        }
    }
    return false;
}

auto ParamAssumedPlain(const std::vector<GenericParam>& generics, const std::vector<uint8_t>& needs,
                       std::string_view name) -> bool
{
    size_t idx = 0;
    if (const auto* p = FindTemplateParam(generics, name, &idx))
    {
        return p->m_PlainBound || (idx < needs.size() && (needs[idx] & k_MarkerNeedPlain) != 0);
    }
    for (const auto& p : generics)
    {
        for (const auto& q : p.m_Projections)
        {
            if (q.m_Name == name)
            {
                return q.m_PlainBound;
            }
        }
    }
    return false;
}

auto VerifyPlainPromiseType(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                            const std::vector<uint8_t>& needs, std::set<std::string>& open, std::string& why) -> bool;

auto VerifyCopyPromiseType(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                           const std::vector<uint8_t>& needs, std::set<std::string>& open, std::string& why) -> bool
{
    if (!TypeMentionsParameter(t))
    {
        if (t.Copyable())
        {
            return true;
        }
        why = CopyReason(program, t);
        if (why.empty())
        {
            why = "`" + DisplayDiagnosticType(program, t) + "` does not copy";
        }
        return false;
    }
    const auto k_Shown = [&]
    {
        return "`" + DisplayDiagnosticType(program, t) + "`";
    };
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
        if (ParamAssumedCopy(generics, needs, t.m_Name.Str()))
        {
            return true;
        }
        why = k_Shown() + " has no `" + DisplayDiagnosticType(program, t) + ": Copy` bound";
        return false;
    case Type::Form::Owner:
        why = k_Shown() + " is an owner (it moves)";
        return false;
    case Type::Form::MutableReference:
        why = k_Shown() + " is an exclusive reference";
        return false;
    case Type::Form::Array:
    case Type::Form::Optional:
    {
        std::string inner;
        if (!t.m_Element || VerifyCopyPromiseType(program, *t.m_Element, generics, needs, open, inner))
        {
            return true;
        }
        why = "its element " + inner;
        return false;
    }
    case Type::Form::Result:
    {
        std::string inner;
        if (t.m_Element && !VerifyCopyPromiseType(program, *t.m_Element, generics, needs, open, inner))
        {
            why = "its value " + inner;
            return false;
        }
        if (t.m_Error && !VerifyCopyPromiseType(program, *t.m_Error, generics, needs, open, inner))
        {
            why = "its error " + inner;
            return false;
        }
        return true;
    }
    case Type::Form::Tuple:
        if (t.m_Params)
        {
            for (const auto& elem : *t.m_Params)
            {
                if (!VerifyCopyPromiseType(program, elem, generics, needs, open, why))
                {
                    return false;
                }
            }
        }
        return true;
    case Type::Form::Named:
        break;
    case Type::Form::SharedReference:
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
    case Type::Form::Interface:
    case Type::Form::FnPointer:
        return true;
    }
    const std::string k_Key = t.m_Name.Str();
    if (!open.insert(k_Key).second)
    {
        return true;
    }
    const auto k_CleanupOpen = [&]
    {
        open.erase(k_Key);
    };
    if (program.m_Structures)
    {
        if (const auto k_Found = program.m_Structures->find(k_Key); k_Found != program.m_Structures->end())
        {
            const auto& inst = *k_Found->second;
            const auto* root = inst.m_InstanceOf ? inst.m_InstanceOf : &inst;
            if (root->m_NotCopy)
            {
                k_CleanupOpen();
                why = k_Shown() + " opted out of Copy";
                return false;
            }
            if (inst.HasDestructor())
            {
                k_CleanupOpen();
                why = k_Shown() + " has a destructor";
                return false;
            }
            if (inst.m_Linear)
            {
                k_CleanupOpen();
                why = k_Shown() + " is linear";
                return false;
            }
            if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple && !root->m_PromisedCopy &&
                !root->m_PromisedPlain)
            {
                k_CleanupOpen();
                why = k_Shown() + " is a public type without `impl Copy`";
                return false;
            }
            if (!root->m_RefStruct && !program.IsLangItem(LangItem::Field, root) &&
                !program.IsLangItem(LangItem::Variant, root) && !program.IsLangItem(LangItem::Type, root) &&
                !program.IsLangItem(LangItem::Method, root))
            {
                for (size_t i = 0; i < root->m_Generics.size() && i < inst.m_InstanceArgs.size(); ++i)
                {
                    if (root->m_Generics[i].m_Linear)
                    {
                        std::string inner;
                        if (!VerifyCopyPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                        {
                            k_CleanupOpen();
                            why = inner;
                            return false;
                        }
                    }
                }
            }
            if (inst.m_InstanceOf && (root->m_PromisedCopy || root->m_PromisedPlain))
            {
                const auto& reqNeeds = root->m_PromisedCopy ? root->m_CopyNeeds : root->m_PlainNeeds;
                if (!reqNeeds.empty())
                {
                    for (size_t i = 0; i < reqNeeds.size() && i < inst.m_InstanceArgs.size(); ++i)
                    {
                        const uint8_t k_Req = reqNeeds[i];
                        std::string inner;
                        if ((k_Req & k_MarkerNeedPlain) != 0)
                        {
                            if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                            {
                                k_CleanupOpen();
                                why = inner;
                                return false;
                            }
                        }
                        else if ((k_Req & k_MarkerNeedCopy) != 0)
                        {
                            if (!VerifyCopyPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                            {
                                k_CleanupOpen();
                                why = inner;
                                return false;
                            }
                        }
                    }
                    k_CleanupOpen();
                    return true;
                }
            }
            for (const auto& field : inst.m_Fields)
            {
                std::string inner;
                if (!VerifyCopyPromiseType(program, field.m_Type, generics, needs, open, inner))
                {
                    k_CleanupOpen();
                    why =
                        "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
                    return false;
                }
            }
            k_CleanupOpen();
            return true;
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto k_Found = program.m_Enumerations->find(k_Key); k_Found != program.m_Enumerations->end())
        {
            const auto& inst = *k_Found->second;
            const auto* root = inst.m_InstanceOf ? inst.m_InstanceOf : &inst;
            if (root->m_NotCopy)
            {
                k_CleanupOpen();
                why = k_Shown() + " opted out of Copy";
                return false;
            }
            if (inst.HasDestructor())
            {
                k_CleanupOpen();
                why = k_Shown() + " has a destructor";
                return false;
            }
            if (inst.m_Linear)
            {
                k_CleanupOpen();
                why = k_Shown() + " is linear";
                return false;
            }
            if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_PromisedCopy &&
                !root->m_PromisedPlain)
            {
                k_CleanupOpen();
                why = k_Shown() + " is a public type without `impl Copy`";
                return false;
            }
            if (!root->m_RefEnum)
            {
                for (size_t i = 0; i < root->m_Generics.size() && i < inst.m_InstanceArgs.size(); ++i)
                {
                    if (root->m_Generics[i].m_Linear)
                    {
                        std::string inner;
                        if (!VerifyCopyPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                        {
                            k_CleanupOpen();
                            why = inner;
                            return false;
                        }
                    }
                }
            }
            if (inst.m_InstanceOf && root->m_PromisedCopy && !root->m_CopyNeeds.empty())
            {
                for (size_t i = 0; i < root->m_CopyNeeds.size() && i < inst.m_InstanceArgs.size(); ++i)
                {
                    const uint8_t k_Req = root->m_CopyNeeds[i];
                    std::string inner;
                    if ((k_Req & k_MarkerNeedPlain) != 0)
                    {
                        if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                        {
                            k_CleanupOpen();
                            why = inner;
                            return false;
                        }
                    }
                    else if ((k_Req & k_MarkerNeedCopy) != 0)
                    {
                        if (!VerifyCopyPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                        {
                            k_CleanupOpen();
                            why = inner;
                            return false;
                        }
                    }
                }
                k_CleanupOpen();
                return true;
            }
            for (const auto& variant : inst.m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    std::string inner;
                    if (!VerifyCopyPromiseType(program, field.m_Type, generics, needs, open, inner))
                    {
                        k_CleanupOpen();
                        why = "variant `" + variant.m_Name + "` payload `" +
                              DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
                        return false;
                    }
                }
            }
            k_CleanupOpen();
            return true;
        }
    }
    k_CleanupOpen();
    return true;
}

auto VerifyCopyPromise(const Program& program, const Structure& decl) -> std::string
{
    if (decl.m_NotCopy)
    {
        return "`" + decl.m_Name + "` opted out of Copy";
    }
    if (decl.HasDestructor())
    {
        return "`" + decl.m_Name + "` has a destructor";
    }
    if (decl.m_Linear)
    {
        return "`" + decl.m_Name + "` is linear";
    }
    const bool k_IgnoreLinearParams = decl.m_RefStruct || program.IsLangItem(LangItem::Field, &decl) ||
                                      program.IsLangItem(LangItem::Variant, &decl) ||
                                      program.IsLangItem(LangItem::Type, &decl) ||
                                      program.IsLangItem(LangItem::Method, &decl);
    if (!k_IgnoreLinearParams)
    {
        for (const auto& p : decl.m_Generics)
        {
            if (p.m_Linear && !ParamAssumedCopy(decl.m_Generics, decl.m_CopyNeeds, p.m_Name))
            {
                return "`" + decl.m_Name + "` has linear parameter `" + p.m_Name + "` without `" + p.m_Name + ": Copy`";
            }
        }
    }
    if (decl.m_Generics.empty())
    {
        for (const auto& field : decl.m_Fields)
        {
            if (!field.m_Type.Copyable())
            {
                std::string inner = CopyReason(program, field.m_Type);
                if (inner.empty())
                {
                    inner = "`" + DisplayDiagnosticType(program, field.m_Type) + "` does not copy";
                }
                return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
            }
        }
        return {};
    }
    std::set<std::string> open;
    open.insert(decl.m_Type.m_Name.Str());
    for (const auto& field : decl.m_Fields)
    {
        std::string inner;
        if (!VerifyCopyPromiseType(program, field.m_Type, decl.m_Generics, decl.m_CopyNeeds, open, inner))
        {
            return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
        }
    }
    return {};
}

auto VerifyCopyPromise(const Program& program, const Enumeration& decl) -> std::string
{
    if (decl.m_NotCopy)
    {
        return "`" + decl.m_Name + "` opted out of Copy";
    }
    if (decl.HasDestructor())
    {
        return "`" + decl.m_Name + "` has a destructor";
    }
    if (decl.m_Linear)
    {
        return "`" + decl.m_Name + "` is linear";
    }
    if (!decl.m_RefEnum)
    {
        for (const auto& p : decl.m_Generics)
        {
            if (p.m_Linear && !ParamAssumedCopy(decl.m_Generics, decl.m_CopyNeeds, p.m_Name))
            {
                return "`" + decl.m_Name + "` has linear parameter `" + p.m_Name + "` without `" + p.m_Name + ": Copy`";
            }
        }
    }
    if (decl.m_Generics.empty())
    {
        for (const auto& variant : decl.m_Variants)
        {
            for (const auto& field : variant.m_Fields)
            {
                if (!field.m_Type.Copyable())
                {
                    std::string inner = CopyReason(program, field.m_Type);
                    if (inner.empty())
                    {
                        inner = "`" + DisplayDiagnosticType(program, field.m_Type) + "` does not copy";
                    }
                    return "variant `" + variant.m_Name + "` payload `" + DisplayDiagnosticType(program, field.m_Type) +
                           "`: " + inner;
                }
            }
        }
        return {};
    }
    std::set<std::string> open;
    open.insert(decl.m_Type.m_Name.Str());
    for (const auto& variant : decl.m_Variants)
    {
        for (const auto& field : variant.m_Fields)
        {
            std::string inner;
            if (!VerifyCopyPromiseType(program, field.m_Type, decl.m_Generics, decl.m_CopyNeeds, open, inner))
            {
                return "variant `" + variant.m_Name + "` payload `" + DisplayDiagnosticType(program, field.m_Type) +
                       "`: " + inner;
            }
        }
    }
    return {};
}

auto VerifyPlainPromiseType(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                            const std::vector<uint8_t>& needs, std::set<std::string>& open, std::string& why) -> bool
{
    if (!TypeMentionsParameter(t))
    {
        if (PlainType(program, t))
        {
            return true;
        }
        why = PlainFailure(program, t);
        if (why.empty())
        {
            why = "`" + DisplayDiagnosticType(program, t) + "` is not Plain";
        }
        return false;
    }
    const auto k_Shown = [&]
    {
        return "`" + DisplayDiagnosticType(program, t) + "`";
    };
    switch (t.m_Form)
    {
    case Type::Form::Parameter:
        if (ParamAssumedPlain(generics, needs, t.m_Name.Str()))
        {
            return true;
        }
        why = k_Shown() + " has no `" + DisplayDiagnosticType(program, t) + ": Plain` bound";
        return false;
    case Type::Form::Array:
    {
        if (t.m_Length == Type::k_Unsized || !t.m_Element)
        {
            why = "an unsized array view";
            return false;
        }
        std::string inner;
        if (VerifyPlainPromiseType(program, *t.m_Element, generics, needs, open, inner))
        {
            return true;
        }
        why = "its element " + inner;
        return false;
    }
    case Type::Form::Pointer:
    case Type::Form::ConstPointer:
        why = k_Shown() + " is a pointer (not every address is valid)";
        return false;
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
        why = k_Shown() + " is a reference";
        return false;
    case Type::Form::Interface:
        why = k_Shown() + " is an interface";
        return false;
    case Type::Form::FnPointer:
        why = k_Shown() + " is a function pointer";
        return false;
    case Type::Form::Owner:
        why = k_Shown() + " is an owner";
        return false;
    case Type::Form::Optional:
        why = k_Shown() + " is an optional (its tag has invalid bit patterns)";
        return false;
    case Type::Form::Result:
        why = k_Shown() + " is a result";
        return false;
    case Type::Form::Tuple:
        if (!t.m_Params)
        {
            why = k_Shown() + " is not Plain";
            return false;
        }
        for (const auto& elem : *t.m_Params)
        {
            std::string inner;
            if (!VerifyPlainPromiseType(program, elem, generics, needs, open, inner))
            {
                why = "its element " + inner;
                return false;
            }
        }
        return true;
    case Type::Form::Named:
        break;
    }
    const std::string k_Key = t.m_Name.Str();
    if (!open.insert(k_Key).second)
    {
        why = k_Shown() + " contains itself by value";
        return false;
    }
    const auto k_CleanupOpen = [&]
    {
        open.erase(k_Key);
    };
    if (!program.m_Structures || program.m_Structures->find(k_Key) == program.m_Structures->end())
    {
        k_CleanupOpen();
        why = k_Shown() + " is not a struct of Plain fields";
        return false;
    }
    const auto& inst = *program.m_Structures->find(k_Key)->second;
    const auto* root = inst.m_InstanceOf ? inst.m_InstanceOf : &inst;
    if (inst.HasDestructor())
    {
        k_CleanupOpen();
        why = k_Shown() + " has a destructor";
        return false;
    }
    if (inst.m_CUnion)
    {
        k_CleanupOpen();
        why = k_Shown() + " is a c union (members overlap)";
        return false;
    }
    if (program.IsLangItem(LangItem::Uninit, root))
    {
        k_CleanupOpen();
        why = k_Shown() + " may hold uninitialized bytes until assume_init";
        return false;
    }
    if (root->m_NotCopy)
    {
        k_CleanupOpen();
        why = k_Shown() + " opted out of Copy";
        return false;
    }
    if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple && !root->m_PromisedPlain)
    {
        k_CleanupOpen();
        why = k_Shown() + " is a public type without `impl Plain`";
        return false;
    }
    for (size_t i = 0; i < root->m_Generics.size() && i < inst.m_InstanceArgs.size(); ++i)
    {
        if (root->m_Generics[i].m_Linear)
        {
            std::string inner;
            if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
            {
                k_CleanupOpen();
                why = inner;
                return false;
            }
        }
    }
    if (inst.m_InstanceOf && root->m_PromisedPlain && !root->m_PlainNeeds.empty())
    {
        for (size_t i = 0; i < root->m_PlainNeeds.size() && i < inst.m_InstanceArgs.size(); ++i)
        {
            if ((root->m_PlainNeeds[i] & k_MarkerNeedPlain) == 0)
            {
                continue;
            }
            std::string inner;
            if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
            {
                k_CleanupOpen();
                why = inner;
                return false;
            }
        }
        k_CleanupOpen();
        return true;
    }
    for (const auto& field : inst.m_Fields)
    {
        std::string inner;
        if (!VerifyPlainPromiseType(program, field.m_Type, generics, needs, open, inner))
        {
            k_CleanupOpen();
            why = "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
            return false;
        }
    }
    if (inst.m_InstanceOf)
    {
        if (const auto k_Pad = GenericPlainPaddingReason(program, *root); !k_Pad.empty())
        {
            k_CleanupOpen();
            why = k_Pad;
            return false;
        }
    }
    k_CleanupOpen();
    return true;
}

auto VerifyPlainPromise(const Program& program, const Structure& decl) -> std::string
{
    if (decl.m_NotCopy)
    {
        return "`" + decl.m_Name + "` opted out of Copy";
    }
    if (decl.HasDestructor())
    {
        return "`" + decl.m_Name + "` has a destructor";
    }
    if (decl.m_CUnion)
    {
        return "`" + decl.m_Name + "` is a c union (members overlap)";
    }
    if (decl.m_COpaque)
    {
        return "`" + decl.m_Name + "` is a c opaque struct";
    }
    if (program.IsLangItem(LangItem::Uninit, &decl))
    {
        return "`" + decl.m_Name + "` may hold uninitialized bytes until assume_init";
    }
    for (const auto& p : decl.m_Generics)
    {
        if (p.m_Linear && !ParamAssumedPlain(decl.m_Generics, decl.m_PlainNeeds, p.m_Name))
        {
            return "`" + decl.m_Name + "` has linear parameter `" + p.m_Name + "` without `" + p.m_Name + ": Plain`";
        }
    }
    if (decl.m_Generics.empty())
    {
        for (const auto& field : decl.m_Fields)
        {
            if (!PlainType(program, field.m_Type))
            {
                std::string inner = PlainFailure(program, field.m_Type);
                if (inner.empty())
                {
                    inner = "`" + DisplayDiagnosticType(program, field.m_Type) + "` is not Plain";
                }
                return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
            }
        }
        if (!StructureHasNoPadding(program, decl))
        {
            std::set<std::string> open;
            std::string why;
            PlainRule(program, decl.m_Type, open, &why);
            return why.empty() ? "has layout padding bytes" : why;
        }
        return {};
    }
    std::set<std::string> open;
    open.insert(decl.m_Type.m_Name.Str());
    for (const auto& field : decl.m_Fields)
    {
        std::string inner;
        if (!VerifyPlainPromiseType(program, field.m_Type, decl.m_Generics, decl.m_PlainNeeds, open, inner))
        {
            return "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
        }
    }
    return GenericPlainPaddingReason(program, decl);
}

} // namespace
auto CheckCapabilityPromises(const Program& program, const Unit& unit) -> SemaBailKind
{
    for (const auto& structure : unit.m_Module.m_Structures)
    {
        if (structure.m_Poisoned || structure.m_SnapshotHydrated)
        {
            continue;
        }
        if (structure.m_PromisedCopy)
        {
            if (const auto k_Err = VerifyCopyPromise(program, structure); !k_Err.empty())
            {
                const auto k_Outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0102",
                                               "'" + structure.m_Name + "' cannot satisfy `impl Copy`: " + k_Err,
                                               structure.m_PromisedCopySpan);
                    });
                if (k_Outcome.m_Bail != SemaBailKind::None)
                {
                    return k_Outcome.m_Bail;
                }
            }
        }
        if (structure.m_PromisedPlain)
        {
            if (const auto k_Err = VerifyPlainPromise(program, structure); !k_Err.empty())
            {
                const auto k_Outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0832",
                                               "'" + structure.m_Name + "' cannot satisfy `impl Plain`: " + k_Err,
                                               structure.m_PromisedPlainSpan);
                    });
                if (k_Outcome.m_Bail != SemaBailKind::None)
                {
                    return k_Outcome.m_Bail;
                }
            }
        }
    }
    for (const auto& enumeration : unit.m_Module.m_Enumerations)
    {
        if (enumeration.m_Poisoned || enumeration.m_SnapshotHydrated)
        {
            continue;
        }
        if (enumeration.m_PromisedCopy)
        {
            if (const auto k_Err = VerifyCopyPromise(program, enumeration); !k_Err.empty())
            {
                const auto k_Outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0102",
                                               "'" + enumeration.m_Name + "' cannot satisfy `impl Copy`: " + k_Err,
                                               enumeration.m_PromisedCopySpan);
                    });
                if (k_Outcome.m_Bail != SemaBailKind::None)
                {
                    return k_Outcome.m_Bail;
                }
            }
        }
        if (enumeration.m_PromisedPlain)
        {
            const auto k_Outcome =
                RecoverNonThrowing(*unit.m_Source,
                                   [&]() -> SemaBailKind
                                   {
                                       return FailNonThrowing(*unit.m_Source, "E0832",
                                                              "'" + enumeration.m_Name +
                                                                  "' cannot satisfy `impl Plain` (enums have invalid "
                                                                  "bit patterns)",
                                                              enumeration.m_PromisedPlainSpan);
                                   });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                return k_Outcome.m_Bail;
            }
        }
    }
    return SemaBailKind::None;
}
void PreviewCapabilityPromises(const Program& program)
{
    for (const auto& unit : program.m_Units)
    {
        if (!unit || unit->m_ShippedStd)
        {
            continue;
        }
        const auto k_EmitPreview = [&](const std::string& name, Span span, std::string_view cap)
        {
            Diagnostic d;
            d.m_Code = DiagnosticRules::k_CapabilityPubPromise.m_Code;
            d.m_Message = "public type '" + name + "' is structurally `" + std::string(cap) + "` but has no `impl " +
                          std::string(cap) + "` promise; external callers will lose `" + std::string(cap) +
                          "` when public promise enforcement turns on";
            d.m_Span = span;
            d.m_Location = unit->m_Source->Locate(span);
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = DiagnosticRules::k_CapabilityPubPromise.m_Kind;
            facts.m_Rule = DiagnosticRules::k_CapabilityPubPromise.m_Name;
            facts.m_Operation = "promise-capability";
            facts.m_Place = name;
            facts.m_Notes.push_back("Add `impl " + std::string(cap) + "` to `" + name +
                                    "` if external callers rely on it.");
            unit->m_Source->m_Warnings.push_back(std::move(d));
        };
        for (const auto& s : unit->m_Module.m_Structures)
        {
            if (!s.m_PublicSymbol || s.m_SnapshotHydrated || s.m_Poisoned || s.m_Closure || s.m_AsyncFn || s.m_COpaque)
            {
                continue;
            }
            if (!s.m_PromisedCopy && !s.m_NotCopy && VerifyCopyPromise(program, s).empty())
            {
                k_EmitPreview(s.m_Name, s.m_Span, "Copy");
            }
            if (!s.m_PromisedPlain && VerifyPlainPromise(program, s).empty())
            {
                k_EmitPreview(s.m_Name, s.m_Span, "Plain");
            }
        }
        for (const auto& e : unit->m_Module.m_Enumerations)
        {
            if (!e.m_PublicSymbol || e.m_SnapshotHydrated || e.m_Poisoned)
            {
                continue;
            }
            if (!e.m_PromisedCopy && !e.m_NotCopy && VerifyCopyPromise(program, e).empty())
            {
                k_EmitPreview(e.m_Name, e.m_Span, "Copy");
            }
        }
    }
}

} // namespace Agni
