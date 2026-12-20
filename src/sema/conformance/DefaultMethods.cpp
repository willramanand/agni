#include "sema/conformance/DefaultMethods.hpp"

#include <algorithm>
#include <cstddef>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/LinkName.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/bindings.h"
#include "sema/generics/parameters.h"
#include "sema/generics/StorePlan.hpp"
#include "sema/instance_types.h"
#include "sema/substitution.h"
#include "sema/types/construction.h"
#include "source/Span.hpp"

namespace Agni
{

namespace
{
auto SubstituteDefaultType(Program& program, const Function& tmpl, const Type& t,
                           const std::vector<std::optional<Type>>& bound,
                           const std::map<std::string, Type>& associatedTypes) -> Type
{
    if (t.form == Type::Parameter)
    {
        if (t.name.starts_with("Self."))
        {
            const auto found = associatedTypes.find(t.name.str().substr(5));
            if (found != associatedTypes.end())
            {
                return found->second;
            }
        }
        return SubstituteGeneric(program, tmpl, t, bound);
    }
    if (!NeedsSubstitution(t))
    {
        return t;
    }
    if (t.form == Type::Named)
    {
        return substitute_instance_type(program, t,
                                        [&](const Type& arg)
                                        {
                                            return SubstituteDefaultType(program, tmpl, arg, bound, associatedTypes);
                                        });
    }
    if (t.signature_leaf())
    {
        return t.map_signature(
            [&](const Type& p)
            {
                return SubstituteDefaultType(program, tmpl, p, bound, associatedTypes);
            });
    }
    if (t.form == Type::Tuple && t.params)
    {
        std::vector<Type> elements;
        elements.reserve(t.params->size());
        for (const auto& p : *t.params)
        {
            elements.push_back(SubstituteDefaultType(program, tmpl, p, bound, associatedTypes));
        }
        return Type::tuple(std::move(elements));
    }
    auto element = SubstituteDefaultType(program, tmpl, *t.element, bound, associatedTypes);
    if (t.form == Type::Result)
    {
        return Type::result(std::move(element), SubstituteDefaultType(program, tmpl, *t.error, bound, associatedTypes));
    }
    if (t.form == Type::Array)
    {
        return rebuild_array_type(std::move(element), t);
    }
    return Type::compose(t.form, std::move(element));
}

} // namespace
auto SynthesizeDefaultMethod(Program& program, std::vector<DefaultConformanceUse>& uses, Unit& unit,
                             const Interface& interface, const Function& r, const Type& target,
                             const std::string& targetSpelling, const std::string& linkName, Span conformanceSpan,
                             bool exposed, const std::vector<GenericParam>* ownerGenerics,
                             const std::vector<Type>& interfaceArgs, const std::map<std::string, Type>& associatedTypes,
                             std::optional<size_t> conformanceStatement) -> Function*
{
    AstArenaScope arenaScope(ensure_arena(unit.module).get());
    Function* tmpl = r.default_template;
    auto made = std::make_unique<Function>();
    made->name = targetSpelling + '.' + r.name;
    made->link_name = linkName;
    made->span = conformanceSpan;
    made->public_symbol = exposed;
    made->unsafe_function = r.unsafe_function;
    made->async_function = r.async_function;
    made->receiver = !r.parameters.empty() && r.parameters[0].name == "self";
    made->method_type = target;
    made->conformance_statement = conformanceStatement;
    made->inline_hint = "inline";
    if (ownerGenerics && !ownerGenerics->empty())
    {
        made->generics = *ownerGenerics;
        made->owner_generics = ownerGenerics->size();
    }
    std::vector<Type> instanceArgs;
    instanceArgs.reserve(tmpl->generics.size());
    instanceArgs.push_back(target);
    for (const auto& a : interfaceArgs)
    {
        instanceArgs.push_back(a);
    }
    const size_t k_MemberStart = 1 + interfaceArgs.size();
    const size_t k_MemberBegin = made->generics.size();
    for (size_t gi = k_MemberStart; gi < tmpl->generics.size(); ++gi)
    {
        GenericParam gp = tmpl->generics[gi];
        gp.type = ScopedParameter(unit, conformanceSpan, gp.name);
        instanceArgs.push_back(gp.type);
        made->generics.push_back(std::move(gp));
    }
    std::vector<std::optional<Type>> bound;
    bound.reserve(instanceArgs.size());
    for (const auto& a : instanceArgs)
    {
        bound.push_back(a);
    }
    for (size_t mi = k_MemberBegin; mi < made->generics.size(); ++mi)
    {
        auto& gp = made->generics[mi];
        if (gp.fn_signature)
        {
            gp.fn_signature = gp.fn_signature->map_signature(
                [&](const Type& p)
                {
                    return SubstituteDefaultType(program, *tmpl, p, bound, associatedTypes);
                });
        }
        for (auto& ia : gp.interface_args)
        {
            for (auto& arg : ia)
            {
                arg = SubstituteDefaultType(program, *tmpl, arg, bound, associatedTypes);
            }
        }
    }
    made->parameters = tmpl->parameters;
    for (size_t i = 0; i < made->parameters.size(); ++i)
    {
        made->parameters[i].type =
            SubstituteDefaultType(program, *tmpl, tmpl->parameters[i].type, bound, associatedTypes);
        made->parameters[i].symbol = static_cast<int>(i);
    }
    made->result = SubstituteDefaultType(program, *tmpl, tmpl->result, bound, associatedTypes);
    made->never_result = tmpl->never_result;
    if (made->result.form == Type::Result && !program.enumerations->contains(made->result.name))
    {
        made->result = ResolveResultShape(program, unit, made->result, conformanceSpan);
    }
    made->borrow_from = tmpl->borrow_from;
    made->borrow_from_more = tmpl->borrow_from_more;
    made->borrow_from_fields = tmpl->borrow_from_fields;
    made->borrow_source = tmpl->borrow_source;
    made->borrow_sources_more = tmpl->borrow_sources_more;
    made->borrow_field = tmpl->borrow_field;
    made->borrow_carried = tmpl->borrow_carried;
    made->receiver_view_written = tmpl->receiver_view_written;
    made->receiver_view_span = tmpl->receiver_view_span;
    made->receiver_view_entries = tmpl->receiver_view_entries;
    made->exported_receiver_view = tmpl->exported_receiver_view;
    made->store_into = BuildStorePlan(program, *made);

    auto call = make_expr();
    call->kind = Expr::Call;
    call->span = conformanceSpan;
    call->text = tmpl->name;
    call->type = r.async_function && tmpl->async_op
                     ? InstantiateType(program, tmpl->async_op, nullptr, instanceArgs, &unit, conformanceSpan)
                     : made->result;
    auto ic = std::make_shared<InstanceCall>();
    ic->generic = tmpl;
    ic->args = instanceArgs;
    if (std::ranges::none_of(ic->args, TypeMentionsParameter))
    {
        call->link_name = instance_link_name(tmpl->link_name, ic->args);
    }
    call->instance_call = std::move(ic);
    for (size_t i = 0; i < made->parameters.size(); ++i)
    {
        auto arg = make_expr();
        arg->kind = Expr::Name;
        arg->span = conformanceSpan;
        arg->text = made->parameters[i].name;
        arg->type = made->parameters[i].type;
        arg->symbol = made->parameters[i].symbol;
        arg->is_place = true;
        if (!made->parameters[i].type.reference())
        {
            auto mv = make_expr();
            mv->kind = Expr::Move;
            mv->span = conformanceSpan;
            mv->text = "move";
            mv->type = made->parameters[i].type;
            mv->args.push_back(std::move(arg));
            call->args.push_back(std::move(mv));
        }
        else
        {
            call->args.push_back(std::move(arg));
        }
    }
    E bodyExpr = std::move(call);
    if (r.async_function)
    {
        auto awaited = make_expr();
        awaited->kind = Expr::Await;
        awaited->span = conformanceSpan;
        awaited->type = made->result;
        if (tmpl->async_poll)
        {
            auto pollCall = std::make_shared<InstanceCall>();
            pollCall->generic = tmpl->async_poll;
            pollCall->args = std::move(instanceArgs);
            if (!TypeMentionsParameter(target))
            {
                awaited->link_name = instance_link_name(tmpl->async_poll->link_name, pollCall->args);
            }
            awaited->instance_call = std::move(pollCall);
        }
        awaited->args.push_back(std::move(bodyExpr));
        bodyExpr = std::move(awaited);
    }
    auto stmt = make_stmt();
    stmt->kind = made->result.name == "void" ? Stmt::Expression : Stmt::Return;
    stmt->span = conformanceSpan;
    stmt->expr = std::move(bodyExpr);
    auto blk = make_stmt();
    blk->kind = Stmt::Block;
    blk->span = conformanceSpan;
    blk->statements.push_back(std::move(stmt));
    made->body = std::move(blk);

    Function* raw = made.get();
    unit.module.synthesized_methods.push_back(std::move(made));
    uses.push_back({&unit, conformanceSpan, target, &interface, r.name, tmpl, interfaceArgs, raw});
    return raw;
}

} // namespace Agni
