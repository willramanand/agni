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

auto ResolveRuntimeSignature(const Program& program, const Unit& unit, Function& f,
                             ContractRole contract) -> SemaBailKind
{
    // LC5 / L5.7: `@runtime::lang_item("scope_entry" | "scoped_spawn")` in std
    // and `@runtime::scope("entry" | "spawn")` in packages mark scoped
    // concurrency.
    bool scope_entry_attr = false;
    bool scoped_spawn_attr = false;
    for (const auto& a : f.annotations)
    {
        if (a.space == "runtime" && a.name == "scope" && a.text)
        {
            scope_entry_attr = scope_entry_attr || *a.text == "entry";
            scoped_spawn_attr = scoped_spawn_attr || *a.text == "spawn";
        }
    }
    if (scope_entry_attr && scoped_spawn_attr)
    {
        return FailNonThrowing(*unit.source, "E0801",
                               "@runtime::scope cannot mark one declaration as both 'entry' and "
                               "'spawn'",
                               f.span);
    }
    auto stmt_has_unsafe = [](const auto& self_ref, const Stmt* st) -> bool
    {
        if (!st)
        {
            return false;
        }
        if (st->unsafe_block)
        {
            return true;
        }
        if (self_ref(self_ref, st->body.get()) || self_ref(self_ref, st->otherwise.get()) ||
            self_ref(self_ref, st->init.get()) || self_ref(self_ref, st->increment.get()))
        {
            return true;
        }
        for (const auto& sub : st->statements)
        {
            if (self_ref(self_ref, sub.get()))
            {
                return true;
            }
        }
        return false;
    };
    if (scoped_spawn_attr && !unit.shipped_std)
    {
        const bool recv_ok = f.receiver && f.parameters.size() >= 2 &&
                             f.parameters[0].type.form == Type::SharedReference && f.parameters[0].type.element &&
                             f.parameters[0].type.element->form == Type::Named;
        std::string recv_struct;
        if (recv_ok)
        {
            const auto it = program.structures->find(f.parameters[0].type.element->name.str());
            if (it != program.structures->end() && it->second->module_name == unit.module.name)
            {
                recv_struct = it->second->name;
            }
        }
        if (recv_struct.empty())
        {
            return FailNonThrowing(*unit.source, "E0801",
                                   "@runtime::scope(\"spawn\") requires a method receiving `&Scope` "
                                   "for a struct declared in this module",
                                   f.span);
        }
        const bool has_unsafe_contract = f.unsafe_function || stmt_has_unsafe(stmt_has_unsafe, f.body.get());
        if (!has_unsafe_contract)
        {
            return FailNonThrowing(*unit.source, "E0801",
                                   "@runtime::scope(\"spawn\") requires an unsafe contract (`unsafe` "
                                   "fn or `unsafe { }` body) backing the scope lifetime",
                                   f.span);
        }
    }
    f.scoped_spawn = contract == ContractRole::ScopedSpawn || scoped_spawn_attr;
    f.scope_entry = contract == ContractRole::ScopeEntry || scope_entry_attr;
    // SA.12 (D-C314): stores into `&mut T` parameters, by signature.
    f.store_into = BuildStorePlan(program, f);
    // LC5: `ContractRole::StableStore` (`ArenaList.push`) stores `value` whole.
    if (contract == ContractRole::StableStore && f.store_into && f.store_into->size() == 1 &&
        f.parameters.size() == 2 && f.parameters[1].type.form == Type::Parameter)
    {
        auto plan = *f.store_into;
        plan[0].whole = true;
        plan[0].opaque = true;
        plan[0].sources = {{1, StoreInto::Value}};
        f.store_into = std::make_shared<const std::vector<StoreInto>>(std::move(plan));
    }
    // H9.2b / LC5: sealed dylib table loaders bound by
    // `ContractRole::ForeignTable`.
    f.foreign_table = contract == ContractRole::ForeignTable;
    f.panic_hook = false;
    for (const auto& a : f.annotations)
    {
        if (a.space == "runtime" && a.name == "panic")
        {
            f.panic_hook = true;
        }
    }
    if (f.panic_hook)
    {
        if (program.library_build)
        {
            return FailNonThrowing(*unit.source, "E0810",
                                   "@runtime::panic is only allowed in executable "
                                   "builds, not libraries",
                                   f.span);
        }
        if (f.receiver || f.name.find('.') != std::string::npos || !f.generics.empty() ||
            f.c_abi != Function::CAbi::None || f.const_fn || f.test || f.bench)
        {
            return FailNonThrowing(*unit.source, "E0810",
                                   "@runtime::panic must be a plain non-generic free function", f.span);
        }
        const bool param_ok = f.parameters.size() == 1 && f.parameters[0].type.form == Type::SharedReference &&
                              f.parameters[0].type.element &&
                              program.is_lang_item(LangItem::PanicInfo, *f.parameters[0].type.element);
        if (!param_ok || !f.never_result)
        {
            return FailNonThrowing(*unit.source, "E0810",
                                   "@runtime::panic function must have signature "
                                   "`fn(&std::panic::PanicInfo): never`",
                                   f.span);
        }
    }
    return SemaBailKind::None;
}
auto CheckScopeEntries(const Program& program, const Unit& unit) -> SemaBailKind
{
    if (!unit.shipped_std)
    {
        for (const auto& f : unit.module.functions)
        {
            if (!f.scope_entry)
            {
                continue;
            }
            const auto outcome = RecoverNonThrowing(
                *unit.source,
                [&]() -> SemaBailKind
                {
                    std::optional<Type> callback_param;
                    if (!f.parameters.empty())
                    {
                        const Type& last = f.parameters.back().type;
                        if (last.form == Type::FnPointer && last.params && last.params->size() == 1)
                        {
                            callback_param = (*last.params)[0];
                        }
                        else if (last.form == Type::Parameter)
                        {
                            for (const auto& gp : f.generics)
                            {
                                if (gp.name == last.name.str() && gp.fn_signature && gp.fn_signature->params &&
                                    gp.fn_signature->params->size() == 1)
                                {
                                    callback_param = (*gp.fn_signature->params)[0];
                                    break;
                                }
                            }
                        }
                    }
                    std::string scope_key;
                    if (callback_param && callback_param->form == Type::SharedReference &&
                        callback_param->element && callback_param->element->form == Type::Named)
                    {
                        const auto it = program.structures->find(callback_param->element->name.str());
                        if (it != program.structures->end() && it->second->module_name == unit.module.name)
                        {
                            scope_key = callback_param->element->name.str();
                        }
                    }
                    const bool has_spawn =
                        !scope_key.empty() &&
                        std::ranges::any_of(unit.module.functions,
                                            [&](const Function& m)
                                            {
                                                return m.scoped_spawn && !m.parameters.empty() &&
                                                       m.parameters[0].type.form == Type::SharedReference &&
                                                       m.parameters[0].type.element &&
                                                       m.parameters[0].type.element->form == Type::Named &&
                                                       m.parameters[0].type.element->name.str() == scope_key;
                                            });
                    if (!has_spawn)
                    {
                        return FailNonThrowing(*unit.source, "E0801",
                                               "@runtime::scope(\"entry\") requires its callback parameter to "
                                               "take `&Scope` for a struct with a `@runtime::scope(\"spawn\")` "
                                               "method in this module",
                                               f.span);
                    }
                    return SemaBailKind::None;
                });
            if (outcome.bail != SemaBailKind::None)
            {
                return outcome.bail;
            }
        }
    }
    return SemaBailKind::None;
}

} // namespace Agni
