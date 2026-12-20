#include "sema/passes/CapabilityPromises.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostic_rules.hpp"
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
bool ParamAssumedCopy(const std::vector<GenericParam>& generics, const std::vector<uint8_t>& needs,
                      std::string_view name)
{
    size_t idx = 0;
    if (const auto* p = FindTemplateParam(generics, name, &idx))
    {
        return p->m_CopyBound || p->m_PlainBound ||
               (idx < needs.size() && (needs[idx] & (k_MarkerNeedCopy | k_MarkerNeedPlain)) != 0);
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

bool ParamAssumedPlain(const std::vector<GenericParam>& generics, const std::vector<uint8_t>& needs,
                       std::string_view name)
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

bool VerifyPlainPromiseType(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                            const std::vector<uint8_t>& needs, std::set<std::string>& open, std::string& why);

bool VerifyCopyPromiseType(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                           const std::vector<uint8_t>& needs, std::set<std::string>& open, std::string& why)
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
    const auto shown = [&]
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
        why = shown() + " has no `" + DisplayDiagnosticType(program, t) + ": Copy` bound";
        return false;
    case Type::Form::Owner:
        why = shown() + " is an owner (it moves)";
        return false;
    case Type::Form::MutableReference:
        why = shown() + " is an exclusive reference";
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
    default:
        return true;
    }
    const std::string key = t.m_Name.Str();
    if (!open.insert(key).second)
    {
        return true;
    }
    const auto cleanup_open = [&]
    {
        open.erase(key);
    };
    if (program.m_Structures)
    {
        if (const auto found = program.m_Structures->find(key); found != program.m_Structures->end())
        {
            const auto& inst = *found->second;
            const auto* root = inst.m_InstanceOf ? inst.m_InstanceOf : &inst;
            if (root->m_NotCopy)
            {
                cleanup_open();
                why = shown() + " opted out of Copy";
                return false;
            }
            if (inst.HasDestructor())
            {
                cleanup_open();
                why = shown() + " has a destructor";
                return false;
            }
            if (inst.m_Linear)
            {
                cleanup_open();
                why = shown() + " is linear";
                return false;
            }
            if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple && !root->m_PromisedCopy &&
                !root->m_PromisedPlain)
            {
                cleanup_open();
                why = shown() + " is a public type without `impl Copy`";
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
                            cleanup_open();
                            why = inner;
                            return false;
                        }
                    }
                }
            }
            if (inst.m_InstanceOf && (root->m_PromisedCopy || root->m_PromisedPlain))
            {
                const auto& req_needs = root->m_PromisedCopy ? root->m_CopyNeeds : root->m_PlainNeeds;
                if (!req_needs.empty())
                {
                    for (size_t i = 0; i < req_needs.size() && i < inst.m_InstanceArgs.size(); ++i)
                    {
                        const uint8_t req = req_needs[i];
                        std::string inner;
                        if ((req & k_MarkerNeedPlain) != 0)
                        {
                            if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                            {
                                cleanup_open();
                                why = inner;
                                return false;
                            }
                        }
                        else if ((req & k_MarkerNeedCopy) != 0)
                        {
                            if (!VerifyCopyPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                            {
                                cleanup_open();
                                why = inner;
                                return false;
                            }
                        }
                    }
                    cleanup_open();
                    return true;
                }
            }
            for (const auto& field : inst.m_Fields)
            {
                std::string inner;
                if (!VerifyCopyPromiseType(program, field.m_Type, generics, needs, open, inner))
                {
                    cleanup_open();
                    why = "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
                    return false;
                }
            }
            cleanup_open();
            return true;
        }
    }
    if (program.m_Enumerations)
    {
        if (const auto found = program.m_Enumerations->find(key); found != program.m_Enumerations->end())
        {
            const auto& inst = *found->second;
            const auto* root = inst.m_InstanceOf ? inst.m_InstanceOf : &inst;
            if (root->m_NotCopy)
            {
                cleanup_open();
                why = shown() + " opted out of Copy";
                return false;
            }
            if (inst.HasDestructor())
            {
                cleanup_open();
                why = shown() + " has a destructor";
                return false;
            }
            if (inst.m_Linear)
            {
                cleanup_open();
                why = shown() + " is linear";
                return false;
            }
            if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_PromisedCopy &&
                !root->m_PromisedPlain)
            {
                cleanup_open();
                why = shown() + " is a public type without `impl Copy`";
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
                            cleanup_open();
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
                    const uint8_t req = root->m_CopyNeeds[i];
                    std::string inner;
                    if ((req & k_MarkerNeedPlain) != 0)
                    {
                        if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                        {
                            cleanup_open();
                            why = inner;
                            return false;
                        }
                    }
                    else if ((req & k_MarkerNeedCopy) != 0)
                    {
                        if (!VerifyCopyPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
                        {
                            cleanup_open();
                            why = inner;
                            return false;
                        }
                    }
                }
                cleanup_open();
                return true;
            }
            for (const auto& variant : inst.m_Variants)
            {
                for (const auto& field : variant.m_Fields)
                {
                    std::string inner;
                    if (!VerifyCopyPromiseType(program, field.m_Type, generics, needs, open, inner))
                    {
                        cleanup_open();
                        why = "variant `" + variant.m_Name + "` payload `" +
                              DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
                        return false;
                    }
                }
            }
            cleanup_open();
            return true;
        }
    }
    cleanup_open();
    return true;
}

std::string VerifyCopyPromise(const Program& program, const Structure& decl)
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
    const bool ignore_linear_params = decl.m_RefStruct || program.IsLangItem(LangItem::Field, &decl) ||
                                      program.IsLangItem(LangItem::Variant, &decl) ||
                                      program.IsLangItem(LangItem::Type, &decl) ||
                                      program.IsLangItem(LangItem::Method, &decl);
    if (!ignore_linear_params)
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

std::string VerifyCopyPromise(const Program& program, const Enumeration& decl)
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

bool VerifyPlainPromiseType(const Program& program, const Type& t, const std::vector<GenericParam>& generics,
                            const std::vector<uint8_t>& needs, std::set<std::string>& open, std::string& why)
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
    const auto shown = [&]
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
        why = shown() + " has no `" + DisplayDiagnosticType(program, t) + ": Plain` bound";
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
        why = shown() + " is a pointer (not every address is valid)";
        return false;
    case Type::Form::SharedReference:
    case Type::Form::MutableReference:
        why = shown() + " is a reference";
        return false;
    case Type::Form::Interface:
        why = shown() + " is an interface";
        return false;
    case Type::Form::FnPointer:
        why = shown() + " is a function pointer";
        return false;
    case Type::Form::Owner:
        why = shown() + " is an owner";
        return false;
    case Type::Form::Optional:
        why = shown() + " is an optional (its tag has invalid bit patterns)";
        return false;
    case Type::Form::Result:
        why = shown() + " is a result";
        return false;
    case Type::Form::Tuple:
        if (!t.m_Params)
        {
            why = shown() + " is not Plain";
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
    const std::string key = t.m_Name.Str();
    if (!open.insert(key).second)
    {
        why = shown() + " contains itself by value";
        return false;
    }
    const auto cleanup_open = [&]
    {
        open.erase(key);
    };
    if (!program.m_Structures || program.m_Structures->find(key) == program.m_Structures->end())
    {
        cleanup_open();
        why = shown() + " is not a struct of Plain fields";
        return false;
    }
    const auto& inst = *program.m_Structures->find(key)->second;
    const auto* root = inst.m_InstanceOf ? inst.m_InstanceOf : &inst;
    if (inst.HasDestructor())
    {
        cleanup_open();
        why = shown() + " has a destructor";
        return false;
    }
    if (inst.m_CUnion)
    {
        cleanup_open();
        why = shown() + " is a c union (members overlap)";
        return false;
    }
    if (program.IsLangItem(LangItem::Uninit, root))
    {
        cleanup_open();
        why = shown() + " may hold uninitialized bytes until assume_init";
        return false;
    }
    if (root->m_NotCopy)
    {
        cleanup_open();
        why = shown() + " opted out of Copy";
        return false;
    }
    if (program.m_StrictCapabilityPromises && root->m_PublicSymbol && !root->m_Tuple && !root->m_PromisedPlain)
    {
        cleanup_open();
        why = shown() + " is a public type without `impl Plain`";
        return false;
    }
    for (size_t i = 0; i < root->m_Generics.size() && i < inst.m_InstanceArgs.size(); ++i)
    {
        if (root->m_Generics[i].m_Linear)
        {
            std::string inner;
            if (!VerifyPlainPromiseType(program, inst.m_InstanceArgs[i], generics, needs, open, inner))
            {
                cleanup_open();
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
                cleanup_open();
                why = inner;
                return false;
            }
        }
        cleanup_open();
        return true;
    }
    for (const auto& field : inst.m_Fields)
    {
        std::string inner;
        if (!VerifyPlainPromiseType(program, field.m_Type, generics, needs, open, inner))
        {
            cleanup_open();
            why = "field `" + field.m_Name + ": " + DisplayDiagnosticType(program, field.m_Type) + "`: " + inner;
            return false;
        }
    }
    if (inst.m_InstanceOf)
    {
        if (auto pad = GenericPlainPaddingReason(program, *root); !pad.empty())
        {
            cleanup_open();
            why = pad;
            return false;
        }
    }
    cleanup_open();
    return true;
}

std::string VerifyPlainPromise(const Program& program, const Structure& decl)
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
            if (const auto err = VerifyCopyPromise(program, structure); !err.empty())
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0102",
                                               "'" + structure.m_Name + "' cannot satisfy `impl Copy`: " + err,
                                               structure.m_PromisedCopySpan);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
        if (structure.m_PromisedPlain)
        {
            if (const auto err = VerifyPlainPromise(program, structure); !err.empty())
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0832",
                                               "'" + structure.m_Name + "' cannot satisfy `impl Plain`: " + err,
                                               structure.m_PromisedPlainSpan);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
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
            if (const auto err = VerifyCopyPromise(program, enumeration); !err.empty())
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0102",
                                               "'" + enumeration.m_Name + "' cannot satisfy `impl Copy`: " + err,
                                               enumeration.m_PromisedCopySpan);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
        if (enumeration.m_PromisedPlain)
        {
            const auto outcome = RecoverNonThrowing(
                *unit.m_Source,
                [&]() -> SemaBailKind
                {
                    return FailNonThrowing(*unit.m_Source, "E0832",
                                           "'" + enumeration.m_Name +
                                               "' cannot satisfy `impl Plain` (enums have invalid "
                                               "bit patterns)",
                                           enumeration.m_PromisedPlainSpan);
                });
            if (outcome.bail != SemaBailKind::None)
            {
                return outcome.bail;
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
        const auto emit_preview = [&](const std::string& name, Span span, std::string_view cap)
        {
            Diagnostic d;
            d.m_Code = diagnostic_rules::capability_pub_promise.code;
            d.m_Message = "public type '" + name + "' is structurally `" + std::string(cap) + "` but has no `impl " +
                        std::string(cap) + "` promise; external callers will lose `" + std::string(cap) +
                        "` when public promise enforcement turns on";
            d.m_Span = span;
            d.m_Location = unit->m_Source->Locate(span);
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = diagnostic_rules::capability_pub_promise.kind;
            facts.m_Rule = diagnostic_rules::capability_pub_promise.name;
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
                emit_preview(s.m_Name, s.m_Span, "Copy");
            }
            if (!s.m_PromisedPlain && VerifyPlainPromise(program, s).empty())
            {
                emit_preview(s.m_Name, s.m_Span, "Plain");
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
                emit_preview(e.m_Name, e.m_Span, "Copy");
            }
        }
    }
}

} // namespace Agni
