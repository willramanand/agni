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
#include "sema/generics/bound_diagnostics.h"
#include "sema/generics/parameter_lookup.h"
#include "sema/generics/parameters.h"
#include "sema/generics/plain_bounds.h"
#include "sema/generics/settle_instances.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/types/nominal_layout.h"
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
        return p->copy_bound || p->plain_bound ||
               (idx < needs.size() && (needs[idx] & (marker_need_copy | marker_need_plain)) != 0);
    }
    for (const auto& p : generics)
    {
        for (const auto& q : p.projections)
        {
            if (q.name == name)
            {
                return q.copy_bound || q.plain_bound;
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
        return p->plain_bound || (idx < needs.size() && (needs[idx] & marker_need_plain) != 0);
    }
    for (const auto& p : generics)
    {
        for (const auto& q : p.projections)
        {
            if (q.name == name)
            {
                return q.plain_bound;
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
        if (t.copyable())
        {
            return true;
        }
        why = CopyReason(program, t);
        if (why.empty())
        {
            why = "`" + display_diagnostic_type(program, t) + "` does not copy";
        }
        return false;
    }
    const auto shown = [&]
    {
        return "`" + display_diagnostic_type(program, t) + "`";
    };
    switch (t.form)
    {
    case Type::Parameter:
        if (ParamAssumedCopy(generics, needs, t.name.str()))
        {
            return true;
        }
        why = shown() + " has no `" + display_diagnostic_type(program, t) + ": Copy` bound";
        return false;
    case Type::Owner:
        why = shown() + " is an owner (it moves)";
        return false;
    case Type::MutableReference:
        why = shown() + " is an exclusive reference";
        return false;
    case Type::Array:
    case Type::Optional:
    {
        std::string inner;
        if (!t.element || VerifyCopyPromiseType(program, *t.element, generics, needs, open, inner))
        {
            return true;
        }
        why = "its element " + inner;
        return false;
    }
    case Type::Result:
    {
        std::string inner;
        if (t.element && !VerifyCopyPromiseType(program, *t.element, generics, needs, open, inner))
        {
            why = "its value " + inner;
            return false;
        }
        if (t.error && !VerifyCopyPromiseType(program, *t.error, generics, needs, open, inner))
        {
            why = "its error " + inner;
            return false;
        }
        return true;
    }
    case Type::Tuple:
        if (t.params)
        {
            for (const auto& elem : *t.params)
            {
                if (!VerifyCopyPromiseType(program, elem, generics, needs, open, why))
                {
                    return false;
                }
            }
        }
        return true;
    case Type::Named:
        break;
    default:
        return true;
    }
    const std::string key = t.name.str();
    if (!open.insert(key).second)
    {
        return true;
    }
    const auto cleanup_open = [&]
    {
        open.erase(key);
    };
    if (program.structures)
    {
        if (const auto found = program.structures->find(key); found != program.structures->end())
        {
            const auto& inst = *found->second;
            const auto* root = inst.instance_of ? inst.instance_of : &inst;
            if (root->not_copy)
            {
                cleanup_open();
                why = shown() + " opted out of Copy";
                return false;
            }
            if (inst.has_destructor())
            {
                cleanup_open();
                why = shown() + " has a destructor";
                return false;
            }
            if (inst.linear)
            {
                cleanup_open();
                why = shown() + " is linear";
                return false;
            }
            if (program.strict_capability_promises && root->public_symbol && !root->tuple && !root->promised_copy &&
                !root->promised_plain)
            {
                cleanup_open();
                why = shown() + " is a public type without `impl Copy`";
                return false;
            }
            if (!root->ref_struct && !program.is_lang_item(LangItem::Field, root) &&
                !program.is_lang_item(LangItem::Variant, root) && !program.is_lang_item(LangItem::Type, root) &&
                !program.is_lang_item(LangItem::Method, root))
            {
                for (size_t i = 0; i < root->generics.size() && i < inst.instance_args.size(); ++i)
                {
                    if (root->generics[i].linear)
                    {
                        std::string inner;
                        if (!VerifyCopyPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
                        {
                            cleanup_open();
                            why = inner;
                            return false;
                        }
                    }
                }
            }
            if (inst.instance_of && (root->promised_copy || root->promised_plain))
            {
                const auto& req_needs = root->promised_copy ? root->copy_needs : root->plain_needs;
                if (!req_needs.empty())
                {
                    for (size_t i = 0; i < req_needs.size() && i < inst.instance_args.size(); ++i)
                    {
                        const uint8_t req = req_needs[i];
                        std::string inner;
                        if ((req & marker_need_plain) != 0)
                        {
                            if (!VerifyPlainPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
                            {
                                cleanup_open();
                                why = inner;
                                return false;
                            }
                        }
                        else if ((req & marker_need_copy) != 0)
                        {
                            if (!VerifyCopyPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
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
            for (const auto& field : inst.fields)
            {
                std::string inner;
                if (!VerifyCopyPromiseType(program, field.type, generics, needs, open, inner))
                {
                    cleanup_open();
                    why = "field `" + field.name + ": " + display_diagnostic_type(program, field.type) + "`: " + inner;
                    return false;
                }
            }
            cleanup_open();
            return true;
        }
    }
    if (program.enumerations)
    {
        if (const auto found = program.enumerations->find(key); found != program.enumerations->end())
        {
            const auto& inst = *found->second;
            const auto* root = inst.instance_of ? inst.instance_of : &inst;
            if (root->not_copy)
            {
                cleanup_open();
                why = shown() + " opted out of Copy";
                return false;
            }
            if (inst.has_destructor())
            {
                cleanup_open();
                why = shown() + " has a destructor";
                return false;
            }
            if (inst.linear)
            {
                cleanup_open();
                why = shown() + " is linear";
                return false;
            }
            if (program.strict_capability_promises && root->public_symbol && !root->promised_copy &&
                !root->promised_plain)
            {
                cleanup_open();
                why = shown() + " is a public type without `impl Copy`";
                return false;
            }
            if (!root->ref_enum)
            {
                for (size_t i = 0; i < root->generics.size() && i < inst.instance_args.size(); ++i)
                {
                    if (root->generics[i].linear)
                    {
                        std::string inner;
                        if (!VerifyCopyPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
                        {
                            cleanup_open();
                            why = inner;
                            return false;
                        }
                    }
                }
            }
            if (inst.instance_of && root->promised_copy && !root->copy_needs.empty())
            {
                for (size_t i = 0; i < root->copy_needs.size() && i < inst.instance_args.size(); ++i)
                {
                    const uint8_t req = root->copy_needs[i];
                    std::string inner;
                    if ((req & marker_need_plain) != 0)
                    {
                        if (!VerifyPlainPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
                        {
                            cleanup_open();
                            why = inner;
                            return false;
                        }
                    }
                    else if ((req & marker_need_copy) != 0)
                    {
                        if (!VerifyCopyPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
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
            for (const auto& variant : inst.variants)
            {
                for (const auto& field : variant.fields)
                {
                    std::string inner;
                    if (!VerifyCopyPromiseType(program, field.type, generics, needs, open, inner))
                    {
                        cleanup_open();
                        why = "variant `" + variant.name + "` payload `" +
                              display_diagnostic_type(program, field.type) + "`: " + inner;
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
    if (decl.not_copy)
    {
        return "`" + decl.name + "` opted out of Copy";
    }
    if (decl.has_destructor())
    {
        return "`" + decl.name + "` has a destructor";
    }
    if (decl.linear)
    {
        return "`" + decl.name + "` is linear";
    }
    const bool ignore_linear_params = decl.ref_struct || program.is_lang_item(LangItem::Field, &decl) ||
                                      program.is_lang_item(LangItem::Variant, &decl) ||
                                      program.is_lang_item(LangItem::Type, &decl) ||
                                      program.is_lang_item(LangItem::Method, &decl);
    if (!ignore_linear_params)
    {
        for (const auto& p : decl.generics)
        {
            if (p.linear && !ParamAssumedCopy(decl.generics, decl.copy_needs, p.name))
            {
                return "`" + decl.name + "` has linear parameter `" + p.name + "` without `" + p.name + ": Copy`";
            }
        }
    }
    if (decl.generics.empty())
    {
        for (const auto& field : decl.fields)
        {
            if (!field.type.copyable())
            {
                std::string inner = CopyReason(program, field.type);
                if (inner.empty())
                {
                    inner = "`" + display_diagnostic_type(program, field.type) + "` does not copy";
                }
                return "field `" + field.name + ": " + display_diagnostic_type(program, field.type) + "`: " + inner;
            }
        }
        return {};
    }
    std::set<std::string> open;
    open.insert(decl.type.name.str());
    for (const auto& field : decl.fields)
    {
        std::string inner;
        if (!VerifyCopyPromiseType(program, field.type, decl.generics, decl.copy_needs, open, inner))
        {
            return "field `" + field.name + ": " + display_diagnostic_type(program, field.type) + "`: " + inner;
        }
    }
    return {};
}

std::string VerifyCopyPromise(const Program& program, const Enumeration& decl)
{
    if (decl.not_copy)
    {
        return "`" + decl.name + "` opted out of Copy";
    }
    if (decl.has_destructor())
    {
        return "`" + decl.name + "` has a destructor";
    }
    if (decl.linear)
    {
        return "`" + decl.name + "` is linear";
    }
    if (!decl.ref_enum)
    {
        for (const auto& p : decl.generics)
        {
            if (p.linear && !ParamAssumedCopy(decl.generics, decl.copy_needs, p.name))
            {
                return "`" + decl.name + "` has linear parameter `" + p.name + "` without `" + p.name + ": Copy`";
            }
        }
    }
    if (decl.generics.empty())
    {
        for (const auto& variant : decl.variants)
        {
            for (const auto& field : variant.fields)
            {
                if (!field.type.copyable())
                {
                    std::string inner = CopyReason(program, field.type);
                    if (inner.empty())
                    {
                        inner = "`" + display_diagnostic_type(program, field.type) + "` does not copy";
                    }
                    return "variant `" + variant.name + "` payload `" + display_diagnostic_type(program, field.type) +
                           "`: " + inner;
                }
            }
        }
        return {};
    }
    std::set<std::string> open;
    open.insert(decl.type.name.str());
    for (const auto& variant : decl.variants)
    {
        for (const auto& field : variant.fields)
        {
            std::string inner;
            if (!VerifyCopyPromiseType(program, field.type, decl.generics, decl.copy_needs, open, inner))
            {
                return "variant `" + variant.name + "` payload `" + display_diagnostic_type(program, field.type) +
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
            why = "`" + display_diagnostic_type(program, t) + "` is not Plain";
        }
        return false;
    }
    const auto shown = [&]
    {
        return "`" + display_diagnostic_type(program, t) + "`";
    };
    switch (t.form)
    {
    case Type::Parameter:
        if (ParamAssumedPlain(generics, needs, t.name.str()))
        {
            return true;
        }
        why = shown() + " has no `" + display_diagnostic_type(program, t) + ": Plain` bound";
        return false;
    case Type::Array:
    {
        if (t.length == Type::unsized || !t.element)
        {
            why = "an unsized array view";
            return false;
        }
        std::string inner;
        if (VerifyPlainPromiseType(program, *t.element, generics, needs, open, inner))
        {
            return true;
        }
        why = "its element " + inner;
        return false;
    }
    case Type::Pointer:
    case Type::ConstPointer:
        why = shown() + " is a pointer (not every address is valid)";
        return false;
    case Type::SharedReference:
    case Type::MutableReference:
        why = shown() + " is a reference";
        return false;
    case Type::Interface:
        why = shown() + " is an interface";
        return false;
    case Type::FnPointer:
        why = shown() + " is a function pointer";
        return false;
    case Type::Owner:
        why = shown() + " is an owner";
        return false;
    case Type::Optional:
        why = shown() + " is an optional (its tag has invalid bit patterns)";
        return false;
    case Type::Result:
        why = shown() + " is a result";
        return false;
    case Type::Tuple:
        if (!t.params)
        {
            why = shown() + " is not Plain";
            return false;
        }
        for (const auto& elem : *t.params)
        {
            std::string inner;
            if (!VerifyPlainPromiseType(program, elem, generics, needs, open, inner))
            {
                why = "its element " + inner;
                return false;
            }
        }
        return true;
    case Type::Named:
        break;
    }
    const std::string key = t.name.str();
    if (!open.insert(key).second)
    {
        why = shown() + " contains itself by value";
        return false;
    }
    const auto cleanup_open = [&]
    {
        open.erase(key);
    };
    if (!program.structures || program.structures->find(key) == program.structures->end())
    {
        cleanup_open();
        why = shown() + " is not a struct of Plain fields";
        return false;
    }
    const auto& inst = *program.structures->find(key)->second;
    const auto* root = inst.instance_of ? inst.instance_of : &inst;
    if (inst.has_destructor())
    {
        cleanup_open();
        why = shown() + " has a destructor";
        return false;
    }
    if (inst.c_union)
    {
        cleanup_open();
        why = shown() + " is a c union (members overlap)";
        return false;
    }
    if (program.is_lang_item(LangItem::Uninit, root))
    {
        cleanup_open();
        why = shown() + " may hold uninitialized bytes until assume_init";
        return false;
    }
    if (root->not_copy)
    {
        cleanup_open();
        why = shown() + " opted out of Copy";
        return false;
    }
    if (program.strict_capability_promises && root->public_symbol && !root->tuple && !root->promised_plain)
    {
        cleanup_open();
        why = shown() + " is a public type without `impl Plain`";
        return false;
    }
    for (size_t i = 0; i < root->generics.size() && i < inst.instance_args.size(); ++i)
    {
        if (root->generics[i].linear)
        {
            std::string inner;
            if (!VerifyPlainPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
            {
                cleanup_open();
                why = inner;
                return false;
            }
        }
    }
    if (inst.instance_of && root->promised_plain && !root->plain_needs.empty())
    {
        for (size_t i = 0; i < root->plain_needs.size() && i < inst.instance_args.size(); ++i)
        {
            if ((root->plain_needs[i] & marker_need_plain) == 0)
            {
                continue;
            }
            std::string inner;
            if (!VerifyPlainPromiseType(program, inst.instance_args[i], generics, needs, open, inner))
            {
                cleanup_open();
                why = inner;
                return false;
            }
        }
        cleanup_open();
        return true;
    }
    for (const auto& field : inst.fields)
    {
        std::string inner;
        if (!VerifyPlainPromiseType(program, field.type, generics, needs, open, inner))
        {
            cleanup_open();
            why = "field `" + field.name + ": " + display_diagnostic_type(program, field.type) + "`: " + inner;
            return false;
        }
    }
    if (inst.instance_of)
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
    if (decl.not_copy)
    {
        return "`" + decl.name + "` opted out of Copy";
    }
    if (decl.has_destructor())
    {
        return "`" + decl.name + "` has a destructor";
    }
    if (decl.c_union)
    {
        return "`" + decl.name + "` is a c union (members overlap)";
    }
    if (decl.c_opaque)
    {
        return "`" + decl.name + "` is a c opaque struct";
    }
    if (program.is_lang_item(LangItem::Uninit, &decl))
    {
        return "`" + decl.name + "` may hold uninitialized bytes until assume_init";
    }
    for (const auto& p : decl.generics)
    {
        if (p.linear && !ParamAssumedPlain(decl.generics, decl.plain_needs, p.name))
        {
            return "`" + decl.name + "` has linear parameter `" + p.name + "` without `" + p.name + ": Plain`";
        }
    }
    if (decl.generics.empty())
    {
        for (const auto& field : decl.fields)
        {
            if (!PlainType(program, field.type))
            {
                std::string inner = PlainFailure(program, field.type);
                if (inner.empty())
                {
                    inner = "`" + display_diagnostic_type(program, field.type) + "` is not Plain";
                }
                return "field `" + field.name + ": " + display_diagnostic_type(program, field.type) + "`: " + inner;
            }
        }
        if (!StructureHasNoPadding(program, decl))
        {
            std::set<std::string> open;
            std::string why;
            PlainRule(program, decl.type, open, &why);
            return why.empty() ? "has layout padding bytes" : why;
        }
        return {};
    }
    std::set<std::string> open;
    open.insert(decl.type.name.str());
    for (const auto& field : decl.fields)
    {
        std::string inner;
        if (!VerifyPlainPromiseType(program, field.type, decl.generics, decl.plain_needs, open, inner))
        {
            return "field `" + field.name + ": " + display_diagnostic_type(program, field.type) + "`: " + inner;
        }
    }
    return GenericPlainPaddingReason(program, decl);
}

} // namespace
auto CheckCapabilityPromises(const Program& program, const Unit& unit) -> SemaBailKind
{
    for (const auto& structure : unit.module.structures)
    {
        if (structure.poisoned || structure.snapshot_hydrated)
        {
            continue;
        }
        if (structure.promised_copy)
        {
            if (const auto err = VerifyCopyPromise(program, structure); !err.empty())
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.source, "E0102",
                                               "'" + structure.name + "' cannot satisfy `impl Copy`: " + err,
                                               structure.promised_copy_span);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
        if (structure.promised_plain)
        {
            if (const auto err = VerifyPlainPromise(program, structure); !err.empty())
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.source, "E0832",
                                               "'" + structure.name + "' cannot satisfy `impl Plain`: " + err,
                                               structure.promised_plain_span);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
    }
    for (const auto& enumeration : unit.module.enumerations)
    {
        if (enumeration.poisoned || enumeration.snapshot_hydrated)
        {
            continue;
        }
        if (enumeration.promised_copy)
        {
            if (const auto err = VerifyCopyPromise(program, enumeration); !err.empty())
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.source, "E0102",
                                               "'" + enumeration.name + "' cannot satisfy `impl Copy`: " + err,
                                               enumeration.promised_copy_span);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
        if (enumeration.promised_plain)
        {
            const auto outcome = RecoverNonThrowing(
                *unit.source,
                [&]() -> SemaBailKind
                {
                    return FailNonThrowing(*unit.source, "E0832",
                                           "'" + enumeration.name +
                                               "' cannot satisfy `impl Plain` (enums have invalid "
                                               "bit patterns)",
                                           enumeration.promised_plain_span);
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
    for (const auto& unit : program.units)
    {
        if (!unit || unit->shipped_std)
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
            d.m_Location = unit->source->Locate(span);
            auto& facts = d.m_Facts.emplace();
            facts.m_Kind = diagnostic_rules::capability_pub_promise.kind;
            facts.m_Rule = diagnostic_rules::capability_pub_promise.name;
            facts.m_Operation = "promise-capability";
            facts.m_Place = name;
            facts.m_Notes.push_back("Add `impl " + std::string(cap) + "` to `" + name +
                                  "` if external callers rely on it.");
            unit->source->m_Warnings.push_back(std::move(d));
        };
        for (const auto& s : unit->module.structures)
        {
            if (!s.public_symbol || s.snapshot_hydrated || s.poisoned || s.closure || s.async_fn || s.c_opaque)
            {
                continue;
            }
            if (!s.promised_copy && !s.not_copy && VerifyCopyPromise(program, s).empty())
            {
                emit_preview(s.name, s.span, "Copy");
            }
            if (!s.promised_plain && VerifyPlainPromise(program, s).empty())
            {
                emit_preview(s.name, s.span, "Plain");
            }
        }
        for (const auto& e : unit->module.enumerations)
        {
            if (!e.public_symbol || e.snapshot_hydrated || e.poisoned)
            {
                continue;
            }
            if (!e.promised_copy && !e.not_copy && VerifyCopyPromise(program, e).empty())
            {
                emit_preview(e.name, e.span, "Copy");
            }
        }
    }
}

} // namespace Agni
