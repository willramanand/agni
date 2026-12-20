#include "sema/passes/RuntimeSignatures.hpp"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/StorePlan.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/StorePlan.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto ResolveRuntimeSignature(const Program& program, const Unit& unit, Function& f, ContractRole contract)
    -> SemaBailKind
{
    // LC5 / L5.7: `@runtime::lang_item("scope_entry" | "scoped_spawn")` in std
    // and `@runtime::scope("entry" | "spawn")` in packages mark scoped
    // concurrency.
    bool scopeEntryAttr = false;
    bool scopedSpawnAttr = false;
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space == "runtime" && a.m_Name == "scope" && a.m_Text)
        {
            scopeEntryAttr = scopeEntryAttr || *a.m_Text == "entry";
            scopedSpawnAttr = scopedSpawnAttr || *a.m_Text == "spawn";
        }
    }
    if (scopeEntryAttr && scopedSpawnAttr)
    {
        return FailNonThrowing(*unit.m_Source, "E0801",
                               "@runtime::scope cannot mark one declaration as both 'entry' and "
                               "'spawn'",
                               f.m_Span);
    }
    const auto k_StmtHasUnsafe = [](const auto& selfRef, const Stmt* st) -> bool
    {
        if (!st)
        {
            return false;
        }
        if (st->m_UnsafeBlock)
        {
            return true;
        }
        if (selfRef(selfRef, st->m_Body.Get()) || selfRef(selfRef, st->m_Otherwise.Get()) ||
            selfRef(selfRef, st->m_Init.Get()) || selfRef(selfRef, st->m_Increment.Get()))
        {
            return true;
        }
        for (const auto& sub : st->m_Statements)
        {
            if (selfRef(selfRef, sub.Get()))
            {
                return true;
            }
        }
        return false;
    };
    if (scopedSpawnAttr && !unit.m_ShippedStd)
    {
        const bool k_RecvOk = f.m_Receiver && f.m_Parameters.size() >= 2 &&
                              f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference &&
                              f.m_Parameters[0].m_Type.m_Element &&
                              f.m_Parameters[0].m_Type.m_Element->m_Form == Type::Form::Named;
        std::string recvStruct;
        if (k_RecvOk)
        {
            const auto k_It = program.m_Structures->find(f.m_Parameters[0].m_Type.m_Element->m_Name.Str());
            if (k_It != program.m_Structures->end() && k_It->second->m_ModuleName == unit.m_Module.m_Name)
            {
                recvStruct = k_It->second->m_Name;
            }
        }
        if (recvStruct.empty())
        {
            return FailNonThrowing(*unit.m_Source, "E0801",
                                   "@runtime::scope(\"spawn\") requires a method receiving `&Scope` "
                                   "for a struct declared in this module",
                                   f.m_Span);
        }
        const bool k_HasUnsafeContract = f.m_UnsafeFunction || k_StmtHasUnsafe(k_StmtHasUnsafe, f.m_Body.Get());
        if (!k_HasUnsafeContract)
        {
            return FailNonThrowing(*unit.m_Source, "E0801",
                                   "@runtime::scope(\"spawn\") requires an unsafe contract (`unsafe` "
                                   "fn or `unsafe { }` body) backing the scope lifetime",
                                   f.m_Span);
        }
    }
    f.m_ScopedSpawn = contract == ContractRole::ScopedSpawn || scopedSpawnAttr;
    f.m_ScopeEntry = contract == ContractRole::ScopeEntry || scopeEntryAttr;
    // SA.12 (D-C314): stores into `&mut T` parameters, by signature.
    f.m_StoreInto = BuildStorePlan(program, f);
    // LC5: `ContractRole::StableStore` (`ArenaList.push`) stores `value` whole.
    if (contract == ContractRole::StableStore && f.m_StoreInto && f.m_StoreInto->size() == 1 &&
        f.m_Parameters.size() == 2 && f.m_Parameters[1].m_Type.m_Form == Type::Form::Parameter)
    {
        auto plan = *f.m_StoreInto;
        plan[0].m_Whole = true;
        plan[0].m_Opaque = true;
        plan[0].m_Sources = {{1, StoreInto::Kind::Value}};
        f.m_StoreInto = std::make_shared<const std::vector<StoreInto>>(std::move(plan));
    }
    // H9.2b / LC5: sealed dylib table loaders bound by
    // `ContractRole::ForeignTable`.
    f.m_ForeignTable = contract == ContractRole::ForeignTable;
    f.m_PanicHook = false;
    for (const auto& a : f.m_Annotations)
    {
        if (a.m_Space == "runtime" && a.m_Name == "panic")
        {
            f.m_PanicHook = true;
        }
    }
    if (f.m_PanicHook)
    {
        if (program.m_LibraryBuild)
        {
            return FailNonThrowing(*unit.m_Source, "E0810",
                                   "@runtime::panic is only allowed in executable "
                                   "builds, not libraries",
                                   f.m_Span);
        }
        if (f.m_Receiver || f.m_Name.find('.') != std::string::npos || !f.m_Generics.empty() ||
            f.m_CAbi != Function::CAbi::None || f.m_ConstFn || f.m_Test || f.m_Bench)
        {
            return FailNonThrowing(*unit.m_Source, "E0810", "@runtime::panic must be a plain non-generic free function",
                                   f.m_Span);
        }
        const bool k_ParamOk = f.m_Parameters.size() == 1 &&
                               f.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference &&
                               f.m_Parameters[0].m_Type.m_Element &&
                               program.IsLangItem(LangItem::PanicInfo, *f.m_Parameters[0].m_Type.m_Element);
        if (!k_ParamOk || !f.m_NeverResult)
        {
            return FailNonThrowing(*unit.m_Source, "E0810",
                                   "@runtime::panic function must have signature "
                                   "`fn(&std::panic::PanicInfo): never`",
                                   f.m_Span);
        }
    }
    return SemaBailKind::None;
}
auto CheckScopeEntries(const Program& program, const Unit& unit) -> SemaBailKind
{
    if (!unit.m_ShippedStd)
    {
        for (const auto& f : unit.m_Module.m_Functions)
        {
            if (!f.m_ScopeEntry)
            {
                continue;
            }
            const auto k_Outcome = RecoverNonThrowing(
                *unit.m_Source,
                [&]() -> SemaBailKind
                {
                    std::optional<Type> callbackParam;
                    if (!f.m_Parameters.empty())
                    {
                        const Type& last = f.m_Parameters.back().m_Type;
                        if (last.m_Form == Type::Form::FnPointer && last.m_Params && last.m_Params->size() == 1)
                        {
                            callbackParam = (*last.m_Params)[0];
                        }
                        else if (last.m_Form == Type::Form::Parameter)
                        {
                            for (const auto& gp : f.m_Generics)
                            {
                                if (gp.m_Name == last.m_Name.Str() && gp.m_FnSignature && gp.m_FnSignature->m_Params &&
                                    gp.m_FnSignature->m_Params->size() == 1)
                                {
                                    callbackParam = (*gp.m_FnSignature->m_Params)[0];
                                    break;
                                }
                            }
                        }
                    }
                    std::string scopeKey;
                    if (callbackParam && callbackParam->m_Form == Type::Form::SharedReference &&
                        callbackParam->m_Element && callbackParam->m_Element->m_Form == Type::Form::Named)
                    {
                        const auto k_It = program.m_Structures->find(callbackParam->m_Element->m_Name.Str());
                        if (k_It != program.m_Structures->end() && k_It->second->m_ModuleName == unit.m_Module.m_Name)
                        {
                            scopeKey = callbackParam->m_Element->m_Name.Str();
                        }
                    }
                    const bool k_HasSpawn =
                        !scopeKey.empty() &&
                        std::ranges::any_of(unit.m_Module.m_Functions,
                                            [&](const Function& m)
                                            {
                                                return m.m_ScopedSpawn && !m.m_Parameters.empty() &&
                                                       m.m_Parameters[0].m_Type.m_Form == Type::Form::SharedReference &&
                                                       m.m_Parameters[0].m_Type.m_Element &&
                                                       m.m_Parameters[0].m_Type.m_Element->m_Form ==
                                                           Type::Form::Named &&
                                                       m.m_Parameters[0].m_Type.m_Element->m_Name.Str() == scopeKey;
                                            });
                    if (!k_HasSpawn)
                    {
                        return FailNonThrowing(*unit.m_Source, "E0801",
                                               "@runtime::scope(\"entry\") requires its callback parameter to "
                                               "take `&Scope` for a struct with a `@runtime::scope(\"spawn\")` "
                                               "method in this module",
                                               f.m_Span);
                    }
                    return SemaBailKind::None;
                });
            if (k_Outcome.m_Bail != SemaBailKind::None)
            {
                return k_Outcome.m_Bail;
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
