#include "sema/passes/DeferredAssertions.hpp"

#include <cstddef>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "const_eval.hpp"
#include "diagnostics/stop.h"
#include "ir/builder.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/display.h"
#include "model/function.h"
#include "model/generic_param.h"
#include "model/interface.h"
#include "model/link_name.h"
#include "model/module.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/generics/ConcreteCalls.hpp"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "sema/generics/bindings.h"
#include "sema/generics/const_evaluation.h"
#include "sema/passes/declaration_recovery.h"
#include "sema/generics/parameters.h"
#include "sema/passes/c_signatures.h"
#include "sema/passes/units.h"
#include "sema/reflection.h"
#include "sema/substitution.h"
#include "source/source_file.h"

namespace crux
{

namespace
{

using StaticAssertMap = std::unordered_map<const Function*, std::vector<const ProgramStaticAssertReq*>>;

auto CheckDeferredAssertsForFn(Program& program, lowering::IrTypes& assertTypes, const StaticAssertMap& assertsByFn,
                               const Function& fn, const std::vector<Type>& args, Source& source, Span span,
                               const std::string& where, bool openArgs) -> SemaBailKind
{
    const auto found = assertsByFn.find(&fn);
    if (found == assertsByFn.end())
    {
        return SemaBailKind::kNone;
    }
    if (!openArgs)
    {
        for (const auto& arg : args)
        {
            if (TypeMentionsParameter(arg))
            {
                return SemaBailKind::kNone;
            }
        }
    }
    for (const ProgramStaticAssertReq* req : found->second)
    {
        const auto hooks = ConstGenericsOf(program, assertTypes, req->site_module);
        const auto outcome = const_eval::expression_in(
            *req->condition, [&](const Expr& call) { return const_callee_of(program, call, false); }, hooks, fn, args);
        if (openArgs && (!outcome.error.empty() || !outcome.value))
        {
            continue;
        }
        if (!outcome.error.empty() || !outcome.value)
        {
            return FailNonThrowing(source, "E0835",
                                   where + ": static_assert condition is not a constant: " + req->message, span);
        }
        if (*outcome.value == 0)
        {
            return FailNonThrowing(source, "E0835", where + ": static_assert failed: " + req->message, span);
        }
    }
    return SemaBailKind::kNone;
}

auto CheckConcreteStaticAsserts(Program& program, const StaticAssertMap& assertsByFn,
                                const GenericCallEdges& edgesByFn, const VerdictBypassContext* bypass,
                                const std::function<void(const std::function<void(std::span<const ConcreteGenericCall>)>&)>& visit)
    -> SemaBailKind
{
    if (assertsByFn.empty())
    {
        return SemaBailKind::kNone;
    }
    // The generic fns whose instances reach a deferred assert through generic calls;
    // `visited` = the instances already checked (each once, at its first concrete call).
    // Both loops only build a set (a fixpoint), so their order cannot reach the output.
    std::unordered_set<const Function*> reachesAssert;
    // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
    for (const auto& [fn, _] : assertsByFn)
    {
        reachesAssert.insert(fn);
    }
    for (bool grew = true; grew;)
    {
        grew = false;
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const auto& [caller, edges] : edgesByFn)
        {
            if (reachesAssert.count(caller) != 0)
            {
                continue;
            }
            for (const auto& edge : edges)
            {
                if (reachesAssert.count(edge.callee) != 0)
                {
                    reachesAssert.insert(caller);
                    grew = true;
                    break;
                }
            }
        }
    }
    lowering::IrTypes assertTypes;
    std::set<std::pair<const Function*, std::string>> visited;
    SemaBailKind bail = SemaBailKind::kNone;
    visit(
        [&](std::span<const ConcreteGenericCall> calls)
        {
            if (bail != SemaBailKind::kNone)
            {
                return;
            }
            for (const auto& call : calls)
            {
                if (reachesAssert.count(call.fn) == 0)
                {
                    continue;
                }
                if (bypass)
                {
                    if (bypass->CachedPass(*call.fn, call.args, edgesByFn))
                    {
                        ++program.instance_verdict_checker_hits;
                        continue;
                    }
                    if (!program.verified_instance_verdicts.empty())
                    {
                        ++program.instance_verdict_checker_misses;
                    }
                }
                // UA2: through the generic calls the instance makes (`outer<U>` calling
                // `needs_open<U>`), each substituted, as instantiation would.
                std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.fn, call.args}};
                const auto outcome = RecoverNonThrowing(
                    *call.unit->source,
                    [&]() -> SemaBailKind
                    {
                        for (size_t pos = 0; pos < worklist.size(); ++pos)
                        {
                            const auto [fn, curArgs] = worklist[pos];
                            std::string argsKey;
                            for (const auto& a : curArgs)
                            {
                                argsKey += display_type(a) + ',';
                            }
                            if (!visited.emplace(fn, argsKey).second)
                            {
                                continue;
                            }
                            if (const auto bail = CheckDeferredAssertsForFn(
                                    program, assertTypes, assertsByFn, *fn, curArgs, *call.unit->source, call.call_span,
                                    "in call to '" + call.fn->name + "'" +
                                        (fn == call.fn ? std::string() : " (through '" + fn->name + "')"),
                                    false);
                                bail != SemaBailKind::kNone)
                            {
                                return bail;
                            }
                                const auto foundEdges = edgesByFn.find(fn);
                                if (foundEdges == edgesByFn.end())
                                {
                                    continue;
                                }
                                std::vector<std::optional<Type>> bound(curArgs.begin(), curArgs.end());
                                for (const auto& edge : foundEdges->second)
                                {
                                    if (reachesAssert.count(edge.callee) == 0)
                                    {
                                        continue;
                                    }
                                    std::vector<Type> nextArgs;
                                    nextArgs.reserve(edge.args.size());
                                    for (const auto& a : edge.args)
                                    {
                                        nextArgs.push_back(SubstituteGeneric(program, *fn, a, bound));
                                    }
                                    worklist.emplace_back(edge.callee, std::move(nextArgs));
                                }
                            }
                            return SemaBailKind::kNone;
                        });
                if (outcome.bail != SemaBailKind::kNone)
                {
                    bail = outcome.bail;
                    return;
                }
            }
        });
    return bail;
}

void SpecializeDualKindDefaults(Program& program, const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                const std::function<bool(const Unit*)>& retainChecks,
                                std::shared_ptr<ProgramBodyChecks>& savedNonRoot, ConstForRequirements& reqsByFn,
                                GenericCallEdges& edgesByFn, StaticAssertMap& assertsByFn,
                                std::vector<std::unique_ptr<ProgramStaticAssertReq>>& specStaticAsserts,
                                std::vector<ProgramStaticAssertReq>& pendingSpecStaticAsserts)
{
    if (defaultConformanceUses.empty())
    {
        return;
    }
    const auto matchesTargetKind = [](Stmt::ConstForInfo::Kind k, bool keepRecord)
    {
        const bool enumKind =
            k == Stmt::ConstForInfo::Kind::Variants || k == Stmt::ConstForInfo::Kind::VariantFields;
        return keepRecord ? !enumKind : enumKind;
    };
    std::function<std::shared_ptr<MatchPattern>(const MatchPattern*)> clonePat =
        [&](const MatchPattern* src) -> std::shared_ptr<MatchPattern>
    {
        if (!src)
        {
            return nullptr;
        }
        auto out = std::make_shared<MatchPattern>();
        out->kind = src->kind;
        out->span = src->span;
        out->name = src->name;
        out->struct_type = src->struct_type;
        out->entries.reserve(src->entries.size());
        for (const auto& entry : src->entries)
        {
            out->entries.push_back(MatchPattern::Entry{entry.key, entry.span, clonePat(entry.sub.get())});
        }
        out->bool_val = src->bool_val;
        out->arity = src->arity;
        out->rest = src->rest;
        return out;
    };
    std::function<E(const Expr&, bool)> cloneExpr = [&](const Expr& src, bool keepRecord) -> E
    {
        auto out = make_expr();
        out->kind = src.kind;
        out->span = src.span;
        out->text = src.text;
        out->args.reserve(src.args.size());
        for (const auto& a : src.args)
        {
            out->args.push_back(a ? cloneExpr(*a, keepRecord) : nullptr);
        }
        out->arms.reserve(src.arms.size());
        for (const auto& arm : src.arms)
        {
            if (!arm)
            {
                out->arms.push_back(nullptr);
                continue;
            }
            auto a = make_match_arm();
            a->span = arm->span;
            a->variant = arm->variant;
            a->fields = arm->fields;
            a->bindings = arm->bindings;
            a->field_indices = arm->field_indices;
            a->symbols = arm->symbols;
            a->types = arm->types;
            a->variant_index = arm->variant_index;
            a->wildcard = arm->wildcard;
            a->terminates = arm->terminates;
            a->positional = arm->positional;
            a->is_struct_pattern = arm->is_struct_pattern;
            a->or_group = arm->or_group;
            a->alternatives.reserve(arm->alternatives.size());
            for (const auto& alt : arm->alternatives)
            {
                MatchArm::PatternAlternative copy;
                copy.span = alt.span;
                copy.variant = alt.variant;
                copy.fields = alt.fields;
                copy.bindings = alt.bindings;
                copy.positional = alt.positional;
                copy.payload_patterns.reserve(alt.payload_patterns.size());
                for (const auto& pp : alt.payload_patterns)
                {
                    copy.payload_patterns.push_back(clonePat(pp.get()));
                }
                a->alternatives.push_back(std::move(copy));
            }
            a->values.reserve(arm->values.size());
            for (const auto& vp : arm->values)
            {
                MatchValuePattern copy;
                copy.low = vp.low ? cloneExpr(*vp.low, keepRecord) : nullptr;
                copy.high = vp.high ? cloneExpr(*vp.high, keepRecord) : nullptr;
                copy.span = vp.span;
                copy.exclusive = vp.exclusive;
                a->values.push_back(std::move(copy));
            }
            a->pattern = clonePat(arm->pattern.get());
            a->payload_patterns.reserve(arm->payload_patterns.size());
            for (const auto& pp : arm->payload_patterns)
            {
                a->payload_patterns.push_back(clonePat(pp.get()));
            }
            a->field_paths = arm->field_paths;
            a->field_tests = arm->field_tests;
            a->drop_paths = arm->drop_paths;
            a->target_conditions = arm->target_conditions;
            a->guard = arm->guard ? cloneExpr(*arm->guard, keepRecord) : nullptr;
            a->expr = arm->expr ? cloneExpr(*arm->expr, keepRecord) : nullptr;
            out->arms.push_back(std::move(a));
        }
        out->count = src.count;
        out->type = src.type;
        out->cast_type = src.cast_type;
        out->constant = src.constant;
        out->floating_constant = src.floating_constant;
        out->symbol = src.symbol;
        out->dyn_slot = src.dyn_slot;
        out->parenthesized = src.parenthesized;
        out->raw_value_read = src.raw_value_read;
        out->range_index = src.range_index;
        out->rest_defaults = src.rest_defaults;
        out->literal = src.literal;
        out->type_args_on_type = src.type_args_on_type;
        out->self_spelled = src.self_spelled;
        out->params_pack = src.params_pack;
        out->tree_depth = src.tree_depth;
        out->module_segments = src.module_segments;
        out->type_args = src.type_args;
        out->instance_call = src.instance_call;
        out->link_name = src.link_name;
        out->bound_interface = src.bound_interface;
        out->dyn_interface = src.dyn_interface;
        out->dyn_slot_calls = src.dyn_slot_calls;
        out->bound_arguments = src.bound_arguments;
        out->borrow_source = src.borrow_source;
        out->borrow_field = src.borrow_field;
        out->borrow_sources_more = src.borrow_sources_more;
        out->packed_align = src.packed_align;
        out->bit_width = src.bit_width;
        out->store_into = src.store_into;
        out->wrap = src.wrap;
        out->borrow_carried = src.borrow_carried;
        out->is_place = src.is_place;
        out->mutable_place = src.mutable_place;
        out->redundant_cast = src.redundant_cast;
        out->union_member = src.union_member;
        out->terminates = src.terminates;
        out->statement_match = src.statement_match;
        out->operands_first = src.operands_first;
        out->fresh_loan = src.fresh_loan;
        out->carried_view = src.carried_view;
        out->store_result = src.store_result;
        out->moves_opaque_inputs = src.moves_opaque_inputs;
        out->scoped_spawn = src.scoped_spawn;
        out->interpolation = src.interpolation;
        out->prechecked = src.prechecked;
        out->result_constructor = src.result_constructor;
        out->layout_query = src.layout_query;
        out->embed_pending = src.embed_pending;
        out->field_names = src.field_names;
        out->field_indices = src.field_indices;
        return out;
    };
    std::function<S(const Stmt&, bool)> cloneStmt = [&](const Stmt& src, bool keepRecord) -> S
    {
        auto out = make_stmt();
        out->kind = src.kind;
        out->mutable_binding = src.mutable_binding;
        out->value_first = src.value_first;
        out->unsafe_block = src.unsafe_block;
        out->if_let_pattern = src.if_let_pattern;
        out->range_for = src.range_for;
        out->for_in = src.for_in;
        out->for_exclusive = src.for_exclusive;
        out->for_enumerate = src.for_enumerate;
        out->destructure_part = src.destructure_part;
        out->destructure_end = src.destructure_end;
        out->consume_self = src.consume_self;
        out->async_let = src.async_let;
        out->symbol = src.symbol;
        out->loop_depth = src.loop_depth;
        out->span = src.span;
        out->name = src.name;
        out->op = src.op;
        out->label = src.label;
        out->destructure = src.destructure;
        out->const_for = src.const_for;
        out->annotation = src.annotation;
        out->type = src.type;
        out->expr = src.expr ? cloneExpr(*src.expr, keepRecord) : nullptr;
        out->condition = src.condition ? cloneExpr(*src.condition, keepRecord) : nullptr;
        out->place = src.place ? cloneExpr(*src.place, keepRecord) : nullptr;
        if (out->expr && !src.expr->arms.empty())
        {
            for (size_t i = 0; i < src.expr->arms.size(); ++i)
            {
                if (src.expr->arms[i] && src.expr->arms[i]->body && out->expr->arms[i])
                {
                    out->expr->arms[i]->body = cloneStmt(*src.expr->arms[i]->body, keepRecord);
                }
            }
        }
        out->statements.reserve(src.statements.size());
        for (const auto& sub : src.statements)
        {
            if (!sub)
            {
                continue;
            }
            if (sub->kind == Stmt::ConstFor && sub->const_for &&
                !matchesTargetKind(sub->const_for->kind, keepRecord))
            {
                continue;
            }
            out->statements.push_back(cloneStmt(*sub, keepRecord));
        }
        auto cloneSub = [&](const S& child) -> S
        {
            if (!child)
            {
                return nullptr;
            }
            if (child->kind == Stmt::ConstFor && child->const_for &&
                !matchesTargetKind(child->const_for->kind, keepRecord))
            {
                auto empty = make_stmt();
                empty->kind = Stmt::Block;
                empty->span = child->span;
                empty->type = Type{"void"};
                return empty;
            }
            return cloneStmt(*child, keepRecord);
        };
        out->body = cloneSub(src.body);
        out->otherwise = cloneSub(src.otherwise);
        out->init = cloneSub(src.init);
        out->increment = cloneSub(src.increment);
        return out;
    };
    // Fix MatchArm::body cloning for MatchPattern value lists and nested expressions if
    // MatchArm appears inside expr->arms of any statement's expr/condition/place:
    std::function<void(Expr&, const Expr&, bool)> fixMatchBodies = [&](Expr& dst, const Expr& src, bool keepRecord)
    {
        for (size_t i = 0; i < src.args.size() && i < dst.args.size(); ++i)
        {
            if (src.args[i] && dst.args[i])
            {
                fixMatchBodies(*dst.args[i], *src.args[i], keepRecord);
            }
        }
        for (size_t i = 0; i < src.arms.size() && i < dst.arms.size(); ++i)
        {
            if (src.arms[i] && dst.arms[i])
            {
                if (src.arms[i]->guard && dst.arms[i]->guard)
                {
                    fixMatchBodies(*dst.arms[i]->guard, *src.arms[i]->guard, keepRecord);
                }
                if (src.arms[i]->expr && dst.arms[i]->expr)
                {
                    fixMatchBodies(*dst.arms[i]->expr, *src.arms[i]->expr, keepRecord);
                }
                if (src.arms[i]->body && !dst.arms[i]->body)
                {
                    dst.arms[i]->body = cloneStmt(*src.arms[i]->body, keepRecord);
                }
            }
        }
    };
    std::function<void(Stmt&, const Stmt&, bool)> fixStmtMatches = [&](Stmt& dst, const Stmt& src, bool keepRecord)
    {
        if (src.expr && dst.expr)
        {
            fixMatchBodies(*dst.expr, *src.expr, keepRecord);
        }
        if (src.condition && dst.condition)
        {
            fixMatchBodies(*dst.condition, *src.condition, keepRecord);
        }
        if (src.place && dst.place)
        {
            fixMatchBodies(*dst.place, *src.place, keepRecord);
        }
        size_t di = 0;
        for (const auto& sub : src.statements)
        {
            if (!sub || (sub->kind == Stmt::ConstFor && sub->const_for &&
                         !matchesTargetKind(sub->const_for->kind, keepRecord)))
            {
                continue;
            }
            if (di < dst.statements.size() && dst.statements[di])
            {
                fixStmtMatches(*dst.statements[di], *sub, keepRecord);
            }
            ++di;
        }
        if (src.body && dst.body &&
            !(src.body->kind == Stmt::ConstFor && src.body->const_for &&
              !matchesTargetKind(src.body->const_for->kind, keepRecord)))
        {
            fixStmtMatches(*dst.body, *src.body, keepRecord);
        }
        if (src.otherwise && dst.otherwise &&
            !(src.otherwise->kind == Stmt::ConstFor && src.otherwise->const_for &&
              !matchesTargetKind(src.otherwise->const_for->kind, keepRecord)))
        {
            fixStmtMatches(*dst.otherwise, *src.otherwise, keepRecord);
        }
    };
    struct SpecKey
    {
        const Unit* unit;
        const Function* tmpl;
        bool keepRecord;
        bool operator==(const SpecKey&) const = default;
    };
    struct SpecKeyHash
    {
        size_t operator()(const SpecKey& k) const
        {
            size_t h = std::hash<const void*>{}(k.unit);
            h ^= std::hash<const void*>{}(k.tmpl) + 0x9e3779b9 + (h << 6) + (h >> 2);
            return h ^ (k.keepRecord ? 1u : 0u);
        }
    };
    std::unordered_map<SpecKey, Function*, SpecKeyHash> specialized;
    for (const auto& use : defaultConformanceUses)
    {
        if (!use.m_Synthesized || !use.m_Unit)
        {
            continue;
        }
        Function* tmpl = use.m_DefaultTemplate;
        if (tmpl && tmpl->body && tmpl->default_needs_record && tmpl->default_needs_enum)
        {
            const bool rec = is_meta_record(program, use.m_Target);
            const bool en = is_meta_enum(program, use.m_Target);
            if (rec || en)
            {
                const bool keepRecord = rec;
                auto& specSlot = specialized[{use.m_Unit, tmpl, keepRecord}];
                if (!specSlot)
                {
                    AstArenaScope arenaScope(ensure_arena(use.m_Unit->module).get());
                    auto spec = std::make_unique<Function>();
                    spec->name = tmpl->name + (keepRecord ? "$rec" : "$enum");
                    spec->link_name = "crux_fn_" + use.m_Unit->module.name + "$$spec$" +
                                      (use.m_Interface ? use.m_Interface->module_name : std::string{}) + '$' +
                                      (use.m_Interface ? use.m_Interface->name : std::string{}) + '.' + use.m_Method +
                                      (keepRecord ? "$rec" : "$enum");
                    spec->public_symbol = true;
                    spec->unsafe_function = tmpl->unsafe_function;
                    spec->receiver = tmpl->receiver;
                    spec->default_needs_record = keepRecord;
                    spec->default_needs_enum = !keepRecord;
                    spec->generics = tmpl->generics;
                    spec->parameters = tmpl->parameters;
                    spec->result = tmpl->result;
                    spec->never_result = tmpl->never_result;
                    spec->borrow_from = tmpl->borrow_from;
                    spec->borrow_from_more = tmpl->borrow_from_more;
                    spec->borrow_from_fields = tmpl->borrow_from_fields;
                    spec->borrow_source = tmpl->borrow_source;
                    spec->borrow_sources_more = tmpl->borrow_sources_more;
                    spec->borrow_field = tmpl->borrow_field;
                    spec->borrow_carried = tmpl->borrow_carried;
                    spec->store_into = tmpl->store_into;
                    spec->body = cloneStmt(*tmpl->body, keepRecord);
                    fixStmtMatches(*spec->body, *tmpl->body, keepRecord);
                    spec->span = {};
                    spec->body->span = {};
                    specSlot = spec.get();
                    use.m_Unit->module.synthesized_methods.push_back(std::move(spec));
                    const bool saveNr = retainChecks(use.m_Unit);
                    if (const auto it = reqsByFn.find(tmpl); it != reqsByFn.end())
                    {
                        auto origReqs = it->second;
                        for (const auto& req : origReqs)
                        {
                            if (req.target.form == Type::Parameter && req.target.name == "Self" &&
                                req.is_enum != !keepRecord)
                            {
                                continue;
                            }
                            ProgramConstForReq sreq = req;
                            sreq.fn = specSlot;
                            if (req.target.form == Type::Parameter && req.target.name == "Self")
                            {
                                sreq.site_module = use.m_Unit->module.name;
                            }
                            reqsByFn[specSlot].push_back(sreq);
                            if (saveNr)
                            {
                                savedNonRoot->const_for_reqs.push_back(std::move(sreq));
                            }
                        }
                    }
                    if (const auto it = edgesByFn.find(tmpl); it != edgesByFn.end())
                    {
                        auto origEdges = it->second;
                        for (const auto& edge : origEdges)
                        {
                            ProgramGenericCallEdge sedge = edge;
                            sedge.caller = specSlot;
                            edgesByFn[specSlot].push_back(sedge);
                            if (saveNr)
                            {
                                savedNonRoot->generic_edges.push_back(std::move(sedge));
                            }
                        }
                    }
                    if (const auto it = assertsByFn.find(tmpl); it != assertsByFn.end())
                    {
                        auto origAsserts = it->second;
                        for (const ProgramStaticAssertReq* sa : origAsserts)
                        {
                            ProgramStaticAssertReq ssa = *sa;
                            ssa.fn = specSlot;
                            specStaticAsserts.push_back(std::make_unique<ProgramStaticAssertReq>(ssa));
                            assertsByFn[specSlot].push_back(specStaticAsserts.back().get());
                            if (saveNr)
                            {
                                pendingSpecStaticAsserts.push_back(std::move(ssa));
                            }
                        }
                    }
                }
                if (use.m_Synthesized->body && !use.m_Synthesized->body->statements.empty() &&
                    use.m_Synthesized->body->statements[0]->expr)
                {
                    auto& top = use.m_Synthesized->body->statements[0]->expr;
                    Expr& call = top->kind == Expr::Await && !top->args.empty() ? *top->args[0] : *top;
                    call.text = specSlot->name;
                    if (call.instance_call)
                    {
                        auto nextIc = std::make_shared<InstanceCall>(*call.instance_call);
                        nextIc->generic = specSlot;
                        if (!TypeMentionsParameter(use.m_Target))
                        {
                            call.link_name = instance_link_name(specSlot->link_name, nextIc->args);
                        }
                        call.instance_call = std::move(nextIc);
                    }
                    if (top->kind == Expr::Await && specSlot->async_poll && top->instance_call)
                    {
                        auto pollIc = std::make_shared<InstanceCall>(*top->instance_call);
                        pollIc->generic = specSlot->async_poll;
                        if (!TypeMentionsParameter(use.m_Target))
                        {
                            top->link_name = instance_link_name(specSlot->async_poll->link_name, pollIc->args);
                        }
                        top->instance_call = std::move(pollIc);
                    }
                }
            }
        }
        if (!use.m_Synthesized->generics.empty() && use.m_Synthesized->body &&
            !use.m_Synthesized->body->statements.empty() && use.m_Synthesized->body->statements[0]->expr)
        {
            const auto& top = use.m_Synthesized->body->statements[0]->expr;
            Expr& call = top->kind == Expr::Await && !top->args.empty() ? *top->args[0] : *top;
            if (call.instance_call && call.instance_call->generic)
            {
                ProgramGenericCallEdge edge{use.m_Synthesized, call.instance_call->generic, call.instance_call->args};
                edgesByFn[use.m_Synthesized].push_back(edge);
                if (retainChecks(use.m_Unit))
                {
                    savedNonRoot->generic_edges.push_back(std::move(edge));
                }
            }
        }
    }
}

auto CheckDefaultConformanceUses(Program& program, const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                 std::span<const DeferredUnitChecks> unitChecks, const ConstForRequirements& reqsByFn,
                                 const GenericCallEdges& edgesByFn, const StaticAssertMap& assertsByFn) -> SemaBailKind
{
    if (defaultConformanceUses.empty())
    {
        return SemaBailKind::kNone;
    }
    lowering::IrTypes assertTypes;
    auto exprMentionsParam = [](const auto& selfT, const Type& t, std::string_view pname) -> bool
    {
        if (t.form == Type::Parameter && t.name == pname)
        {
            return true;
        }
        if ((t.element && selfT(selfT, *t.element, pname)) || (t.error && selfT(selfT, *t.error, pname)))
        {
            return true;
        }
        if (t.args)
        {
            for (const auto& a : *t.args)
            {
                if (selfT(selfT, a.type, pname))
                {
                    return true;
                }
            }
        }
        if (t.params)
        {
            for (const auto& p : *t.params)
            {
                if (selfT(selfT, p, pname))
                {
                    return true;
                }
            }
        }
        return false;
    };
    std::set<std::pair<const Function*, std::string>> recordedSelfHits;
    for (const auto& entry : unitChecks)
    {
        for (const auto& hit : entry.defaultSelfHits)
        {
            recordedSelfHits.insert(hit);
        }
    }
    std::unordered_map<std::string_view, const Function*> fnByLinkName;
    bool fnByLinkNameBuilt = false;
    auto findFnByLink = [&](std::string_view link) -> const Function*
    {
        if (link.empty())
        {
            return nullptr;
        }
        if (!fnByLinkNameBuilt)
        {
            fnByLinkNameBuilt = true;
            for (const auto& uptr : program.units)
            {
                if (!uptr)
                {
                    continue;
                }
                for (const auto& f : uptr->module.functions)
                {
                    if (!f.link_name.empty())
                    {
                        fnByLinkName.emplace(f.link_name, &f);
                    }
                }
                for (const auto& f : uptr->module.synthesized_methods)
                {
                    if (f && !f->link_name.empty())
                    {
                        fnByLinkName.emplace(f->link_name, f.get());
                    }
                }
            }
        }
        const auto it = fnByLinkName.find(link);
        return it == fnByLinkName.end() ? nullptr : it->second;
    };
    auto defaultParamEquatesSelf = [&](const Function& tmpl, std::string_view pname) -> bool
    {
        if (recordedSelfHits.contains({&tmpl, std::string(pname)}))
        {
            return true;
        }
        if (!tmpl.body)
        {
            return false;
        }
        auto isPurePname = [&](const Type& t)
        {
            return exprMentionsParam(exprMentionsParam, t, pname) && !exprMentionsParam(exprMentionsParam, t, "Self");
        };
        auto isSelfType = [&](const Type& t) { return exprMentionsParam(exprMentionsParam, t, "Self"); };
        auto typesEquate = [&](const Type& a, const Type& b)
        { return (isSelfType(a) && isPurePname(b)) || (isPurePname(a) && isSelfType(b)); };
        bool found = false;
        std::function<void(const Expr&)> visitEx = [&](const Expr& e)
        {
            if (found)
            {
                return;
            }
            if ((e.kind == Expr::Call || e.kind == Expr::MethodCall) && e.instance_call && e.instance_call->generic)
            {
                const Function& callee = *e.instance_call->generic;
                const size_t offset =
                    (e.kind == Expr::MethodCall && e.args.size() == callee.parameters.size() + 1) ? 1 : 0;
                for (size_t i = 0; i + offset < e.args.size() && i < callee.parameters.size(); ++i)
                {
                    if (!e.args[i + offset])
                    {
                        continue;
                    }
                    if (isPurePname(e.args[i + offset]->type))
                    {
                        const Type expected = SubstituteGeneric(program, callee, callee.parameters[i].type,
                                                                [&]
                                                                {
                                                                    std::vector<std::optional<Type>> b;
                                                                    b.reserve(e.instance_call->args.size());
                                                                    for (const auto& a : e.instance_call->args)
                                                                    {
                                                                        b.push_back(a);
                                                                    }
                                                                    return b;
                                                                }());
                        if (isSelfType(expected))
                        {
                            found = true;
                            return;
                        }
                    }
                }
            }
            else if (e.kind == Expr::Call || e.kind == Expr::MethodCall)
            {
                if (const Function* callee = findFnByLink(e.link_name.str()))
                {
                    const size_t offset =
                        (e.kind == Expr::MethodCall && e.args.size() == callee->parameters.size() + 1) ? 1 : 0;
                    for (size_t i = 0; i + offset < e.args.size() && i < callee->parameters.size(); ++i)
                    {
                        if (e.args[i + offset] && typesEquate(e.args[i + offset]->type, callee->parameters[i].type))
                        {
                            found = true;
                            return;
                        }
                    }
                }
            }
            if (e.kind == Expr::Binary && e.args.size() == 2 && e.args[0] && e.args[1] &&
                typesEquate(e.args[0]->type, e.args[1]->type))
            {
                found = true;
                return;
            }
            if (e.kind == Expr::ArrayLiteral || e.kind == Expr::ArrayRepeat)
            {
                const Type elem = e.type.element ? *e.type.element : e.type;
                for (const auto& a : e.args)
                {
                    if (a && typesEquate(elem, a->type))
                    {
                        found = true;
                        return;
                    }
                }
            }
            if (e.kind == Expr::Match)
            {
                for (const auto& arm : e.arms)
                {
                    if (arm && arm->expr && typesEquate(e.type, arm->expr->type))
                    {
                        found = true;
                        return;
                    }
                }
            }
            for (const auto& a : e.args)
            {
                if (a)
                {
                    visitEx(*a);
                }
            }
            for (const auto& arm : e.arms)
            {
                if (arm && arm->guard)
                {
                    visitEx(*arm->guard);
                }
                if (arm && arm->expr)
                {
                    visitEx(*arm->expr);
                }
            }
        };
        std::function<void(const Stmt&)> visitSt = [&](const Stmt& st)
        {
            if (found)
            {
                return;
            }
            if (st.kind == Stmt::Binding && st.expr && typesEquate(st.type, st.expr->type))
            {
                found = true;
                return;
            }
            if (st.kind == Stmt::Assign && st.place && st.expr && typesEquate(st.place->type, st.expr->type))
            {
                found = true;
                return;
            }
            if (st.kind == Stmt::Return && st.expr && typesEquate(tmpl.result, st.expr->type))
            {
                found = true;
                return;
            }
            for (const E* ep : {&st.expr, &st.condition, &st.place})
            {
                if (*ep)
                {
                    visitEx(**ep);
                }
            }
            if (st.expr)
            {
                for (const auto& arm : st.expr->arms)
                {
                    if (arm && arm->body)
                    {
                        visitSt(*arm->body);
                    }
                }
            }
            for (const auto& sub : st.statements)
            {
                if (sub)
                {
                    visitSt(*sub);
                }
            }
            for (const S* sp : {&st.body, &st.otherwise, &st.init, &st.increment})
            {
                if (*sp)
                {
                    visitSt(**sp);
                }
            }
        };
        visitSt(*tmpl.body);
        return found;
    };
    for (const auto& use : defaultConformanceUses)
    {
        if (use.m_Interface && use.m_DefaultTemplate)
        {
            bool failedRhsSelf = false;
            const auto outcome = RecoverNonThrowing(
                *use.m_Unit->source,
                [&]() -> SemaBailKind
                {
                    for (size_t k = 0; k < use.m_Interface->generics.size() && k < use.m_InterfaceArgs.size(); ++k)
                    {
                        const auto& gp = use.m_Interface->generics[k];
                        if (gp.default_type && gp.default_type->name == "Self" &&
                            use.m_InterfaceArgs[k] != use.m_Target &&
                            defaultParamEquatesSelf(*use.m_DefaultTemplate, gp.name))
                        {
                            failedRhsSelf = true;
                            return FailNonThrowing(*use.m_Unit->source, "E0413",
                                                   display_type(use.m_Target) + " impl " + use.m_Interface->name +
                                                       "<" + display_type(use.m_InterfaceArgs[k]) +
                                                       "> cannot inherit default '" + use.m_Method +
                                                       "' (requires " + gp.name + " == Self); define `fn " +
                                                       display_type(use.m_Target) + '.' + use.m_Method +
                                                       "` explicitly",
                                                   use.m_Span);
                        }
                    }
                    return SemaBailKind::kNone;
                });
            if (outcome.bail != SemaBailKind::kNone)
            {
                return outcome.bail;
            }
            if (failedRhsSelf)
            {
                continue;
            }
        }
        if (TypeMentionsParameter(use.m_Target))
        {
            // UA2: `Wrap<T> impl Decode` with a hidden field fails for every T.
            std::vector<Type> openArgs{use.m_Target};
            openArgs.insert(openArgs.end(), use.m_InterfaceArgs.begin(), use.m_InterfaceArgs.end());
            const auto outcome = RecoverNonThrowing(
                *use.m_Unit->source,
                [&]() -> SemaBailKind
                {
                    return CheckDeferredAssertsForFn(program, assertTypes, assertsByFn, *use.m_DefaultTemplate,
                                                     openArgs, *use.m_Unit->source, use.m_Span,
                                                     "in conformance " + display_type(use.m_Target) + " impl " +
                                                         use.m_Interface->name,
                                                     true);
                });
            if (outcome.bail != SemaBailKind::kNone)
            {
                return outcome.bail;
            }
            continue;
        }
        std::vector<Type> startArgs;
        startArgs.reserve(1 + use.m_InterfaceArgs.size());
        startArgs.push_back(use.m_Target);
        for (const auto& a : use.m_InterfaceArgs)
        {
            startArgs.push_back(a);
        }
        std::vector<std::pair<const Function*, std::vector<Type>>> worklist{
            {use.m_DefaultTemplate, std::move(startArgs)}};
        std::set<std::pair<const Function*, std::string>> visited;
        const auto outcome = RecoverNonThrowing(
            *use.m_Unit->source,
            [&]() -> SemaBailKind
            {
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto [fn, curArgs] = worklist[pos];
                    std::string argsKey;
                    for (const auto& a : curArgs)
                    {
                        argsKey += display_type(a) + ',';
                    }
                    if (!visited.emplace(fn, argsKey).second)
                    {
                        continue;
                    }
                    const bool bothKinds = fn->default_needs_record && fn->default_needs_enum;
                    if (bothKinds)
                    {
                        if (!curArgs.empty() && !is_meta_record(program, curArgs[0]) &&
                            !is_meta_enum(program, curArgs[0]) && !TypeMentionsParameter(curArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                   "in conformance " + display_type(use.m_Target) + " impl " +
                                                       use.m_Interface->name + ": type " + display_type(curArgs[0]) +
                                                       " does not implement meta::Record or meta::Enum (expected "
                                                       "a `struct`, `c struct`, or `enum`)",
                                                   use.m_Span);
                        }
                    }
                    else
                    {
                        if (fn->default_needs_record && !curArgs.empty() && !TypeMentionsParameter(curArgs[0]) &&
                            !is_meta_record(program, curArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                   "in conformance " + display_type(use.m_Target) + " impl " +
                                                       use.m_Interface->name + ": type " + display_type(curArgs[0]) +
                                                       " does not implement meta::Record "
                                                       "(expected a `struct` or `c struct`)",
                                                   use.m_Span);
                        }
                        if (fn->default_needs_enum && !curArgs.empty() && !TypeMentionsParameter(curArgs[0]) &&
                            !is_meta_enum(program, curArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                   "in conformance " + display_type(use.m_Target) + " impl " +
                                                       use.m_Interface->name + ": type " + display_type(curArgs[0]) +
                                                       " does not implement meta::Enum "
                                                       "(expected an `enum`)",
                                                   use.m_Span);
                        }
                    }
                    std::vector<std::optional<Type>> bound;
                    bound.reserve(curArgs.size());
                    for (const auto& a : curArgs)
                    {
                        bound.push_back(a);
                    }
                    if (const auto foundReqs = reqsByFn.find(fn); foundReqs != reqsByFn.end())
                    {
                        for (const auto& req : foundReqs->second)
                        {
                            const Type subTarget = SubstituteGeneric(program, *fn, req.target, bound);
                            if (TypeMentionsParameter(subTarget))
                            {
                                continue;
                            }
                            if (bothKinds && fn == use.m_DefaultTemplate && req.target.form == Type::Parameter &&
                                req.target.name == "Self")
                            {
                                if (req.is_enum && is_meta_record(program, subTarget))
                                {
                                    continue;
                                }
                                if (!req.is_enum && is_meta_enum(program, subTarget))
                                {
                                    continue;
                                }
                            }
                            if (req.is_enum)
                            {
                                if (!is_meta_enum(program, subTarget))
                                {
                                    return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                           "in conformance " + display_type(use.m_Target) + " impl " +
                                                               use.m_Interface->name + ": type " +
                                                               display_type(subTarget) +
                                                               " does not implement meta::Enum (expected an "
                                                               "`enum`)",
                                                           use.m_Span);
                                }
                                CheckConstForTarget(program, req, subTarget, *use.m_Unit->source, use.m_Span,
                                                    [&] {
                                                        return "in conformance " + display_type(use.m_Target) +
                                                               " impl " + use.m_Interface->name;
                                                    });
                                continue;
                            }
                            if (!is_meta_record(program, subTarget))
                            {
                                return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                       "in conformance " + display_type(use.m_Target) + " impl " +
                                                           use.m_Interface->name + ": type " +
                                                           display_type(subTarget) +
                                                           " does not implement meta::Record (expected a "
                                                           "`struct` or `c struct`)",
                                                       use.m_Span);
                            }
                            const std::string& siteMod =
                                (fn->default_body_template && bothKinds && use.m_Unit) ? use.m_Unit->module.name
                                                                                       : req.site_module;
                            CheckConstForTarget(
                                program, req, subTarget, *use.m_Unit->source, use.m_Span,
                                [&]
                                {
                                    return "in conformance " + display_type(use.m_Target) + " impl " +
                                           use.m_Interface->name;
                                },
                                siteMod);
                        }
                    }
                    if (const auto bail = CheckDeferredAssertsForFn(
                            program, assertTypes, assertsByFn, *fn, curArgs, *use.m_Unit->source, use.m_Span,
                            "in conformance " + display_type(use.m_Target) + " impl " + use.m_Interface->name, false);
                        bail != SemaBailKind::kNone)
                    {
                        return bail;
                    }
                    if (const auto foundEdges = edgesByFn.find(fn); foundEdges != edgesByFn.end())
                    {
                        for (const auto& edge : foundEdges->second)
                        {
                            std::vector<Type> nextArgs;
                            nextArgs.reserve(edge.args.size());
                            for (const auto& a : edge.args)
                            {
                                nextArgs.push_back(SubstituteGeneric(program, *fn, a, bound));
                            }
                            for (size_t k = 0; k < nextArgs.size() && k < edge.callee->generics.size(); ++k)
                            {
                                if (edge.callee->generics[k].record_bound && !TypeMentionsParameter(nextArgs[k]) &&
                                    !is_meta_record(program, nextArgs[k]))
                                {
                                    return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                           "in conformance " + display_type(use.m_Target) + " impl " +
                                                               use.m_Interface->name + ": type " +
                                                               display_type(nextArgs[k]) +
                                                               " does not implement meta::Record (expected a "
                                                               "`struct` or `c struct`)",
                                                           use.m_Span);
                                }
                                if (edge.callee->generics[k].enum_bound && !TypeMentionsParameter(nextArgs[k]) &&
                                    !is_meta_enum(program, nextArgs[k]))
                                {
                                    return FailNonThrowing(*use.m_Unit->source, "E0102",
                                                           "in conformance " + display_type(use.m_Target) + " impl " +
                                                               use.m_Interface->name + ": type " +
                                                               display_type(nextArgs[k]) +
                                                               " does not implement meta::Enum (expected an "
                                                               "`enum`)",
                                                           use.m_Span);
                                }
                            }
                            worklist.emplace_back(edge.callee, std::move(nextArgs));
                        }
                    }
                }
                return SemaBailKind::kNone;
            });
        if (outcome.bail != SemaBailKind::kNone)
        {
            return outcome.bail;
        }
    }
    return SemaBailKind::kNone;
}

auto CheckGenericCExports(Program& program, const PhaseUnits& units, std::span<const DeferredUnitChecks> unitChecks,
                          const GenericCallEdges& edgesByFn) -> SemaBailKind
{
    // L7.9 Part 2: validate concrete instantiations of generic `export C fn`s and reject
    // uninstantiated ones cleanly with E0609.
    std::unordered_set<const Function*> genericCExports;
    for (size_t index : units.DependencyOrder())
    {
        for (const auto& f : program.units[index]->module.functions)
        {
            if (f.c_abi == Function::CAbi::Export && !f.generics.empty() && !f.poisoned)
            {
                genericCExports.insert(&f);
            }
        }
    }
    if (genericCExports.empty())
    {
        return SemaBailKind::kNone;
    }
    std::unordered_set<const Function*> reachesCExport = genericCExports;
    for (bool grew = true; grew;)
    {
        grew = false;
        // NOLINTNEXTLINE(bugprone-nondeterministic-pointer-iteration-order)
        for (const auto& [caller, edges] : edgesByFn)
        {
            if (reachesCExport.contains(caller))
            {
                continue;
            }
            for (const auto& edge : edges)
            {
                if (reachesCExport.contains(edge.callee))
                {
                    reachesCExport.insert(caller);
                    grew = true;
                    break;
                }
            }
        }
    }
    std::unordered_set<const Function*> seenCExports;
    for (const auto& entry : unitChecks)
    {
        for (const auto& call : entry.concreteCalls)
        {
            if (!reachesCExport.contains(call.fn))
            {
                continue;
            }
            const auto outcome = RecoverNonThrowing(
                *call.unit->source,
                [&]() -> SemaBailKind
                {
                    std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.fn, call.args}};
                    std::set<std::pair<const Function*, std::string>> visited;
                    for (size_t pos = 0; pos < worklist.size(); ++pos)
                    {
                        const auto [fn, curArgs] = worklist[pos];
                        std::string argsKey;
                        for (const auto& a : curArgs)
                        {
                            argsKey += display_type(a) + ',';
                        }
                        if (!visited.emplace(fn, argsKey).second)
                        {
                            continue;
                        }
                        std::vector<std::optional<Type>> bound;
                        bound.reserve(curArgs.size());
                        for (const auto& a : curArgs)
                        {
                            bound.push_back(a);
                        }
                        if (genericCExports.contains(fn))
                        {
                            seenCExports.insert(fn);
                            bool allConcrete = true;
                            for (const auto& p : fn->parameters)
                            {
                                Type sub = SubstituteGeneric(program, *fn, p.type, bound);
                                if (TypeMentionsParameter(sub))
                                {
                                    allConcrete = false;
                                }
                                else if (const auto bail = CheckCSignatureType(program, *call.unit, fn->abi, sub, sub,
                                                                               call.call_span, false);
                                         bail != SemaBailKind::kNone)
                                {
                                    return bail;
                                }
                            }
                            const Type subRes = SubstituteGeneric(program, *fn, fn->result, bound);
                            if (TypeMentionsParameter(subRes))
                            {
                                allConcrete = false;
                            }
                            else if (const auto bail = CheckCSignatureType(program, *call.unit, fn->abi, subRes, subRes,
                                                                           call.call_span, true);
                                     bail != SemaBailKind::kNone)
                            {
                                return bail;
                            }
                            if (allConcrete)
                            {
                                if (const auto bail = CheckCallingConventionNonThrowing(program, *call.unit->source,
                                                                                        fn->abi, call.call_span);
                                    bail != SemaBailKind::kNone)
                                {
                                    return bail;
                                }
                            }
                        }
                        if (const auto foundEdges = edgesByFn.find(fn); foundEdges != edgesByFn.end())
                        {
                            for (const auto& edge : foundEdges->second)
                            {
                                if (!reachesCExport.contains(edge.callee))
                                {
                                    continue;
                                }
                                std::vector<Type> nextArgs;
                                nextArgs.reserve(edge.args.size());
                                for (const auto& a : edge.args)
                                {
                                    nextArgs.push_back(SubstituteGeneric(program, *fn, a, bound));
                                }
                                worklist.emplace_back(edge.callee, std::move(nextArgs));
                            }
                        }
                    }
                    return SemaBailKind::kNone;
                });
            if (outcome.bail != SemaBailKind::kNone)
            {
                return outcome.bail;
            }
        }
    }
    for (const auto& entry : unitChecks)
    {
        if (!entry.unit)
        {
            continue;
        }
        auto& unit = *entry.unit;
        for (const auto& f : unit.module.functions)
        {
            if (genericCExports.contains(&f) && !seenCExports.contains(&f))
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.source, "E0609",
                                               "uninstantiated generic `export C fn` '" + f.name +
                                                   "' cannot be exported; call or take a specialization or "
                                                   "remove `export C`",
                                               f.span);
                    });
                if (outcome.bail != SemaBailKind::kNone)
                {
                    return outcome.bail;
                }
            }
        }
    }
    return SemaBailKind::kNone;
}

} // namespace

void CheckDeferredBodyObligations(Program& program, const PhaseUnits& units,
                                  const std::vector<DefaultConformanceUse>& defaultConformanceUses,
                                  std::span<const DeferredUnitChecks> unitChecks)
{
    // UA.2 & UA.4: eager E0806 / meta::Record check for concrete generic calls and
    // derived interface default bodies (errors reported at call / conformance site).
    ConstForRequirements reqsByFn;
    GenericCallEdges edgesByFn;
    StaticAssertMap assertsByFn;
    std::vector<std::unique_ptr<ProgramStaticAssertReq>> specStaticAsserts;
    std::vector<ProgramStaticAssertReq> pendingSpecStaticAsserts;
    std::shared_ptr<ProgramBodyChecks> savedNonRoot;
    if (!units.RootOnly())
    {
        savedNonRoot = std::make_shared<ProgramBodyChecks>();
        if (units.HasHydrated() && program.non_root_body_checks)
        {
            *savedNonRoot = *program.non_root_body_checks;
            for (const auto& req : savedNonRoot->const_for_reqs)
            {
                reqsByFn[req.fn].push_back(req);
            }
            for (const auto& edge : savedNonRoot->generic_edges)
            {
                edgesByFn[edge.caller].push_back(edge);
            }
        }
    }
    else if (program.non_root_body_checks)
    {
        savedNonRoot = program.non_root_body_checks;
        for (const auto& req : savedNonRoot->const_for_reqs)
        {
            reqsByFn[req.fn].push_back(req);
        }
        for (const auto& edge : savedNonRoot->generic_edges)
        {
            edgesByFn[edge.caller].push_back(edge);
        }
        for (const auto& req : savedNonRoot->static_assert_reqs)
        {
            assertsByFn[req.fn].push_back(&req);
        }
    }
    const auto retainChecks = [&](const Unit* unit)
    { return !units.RootOnly() && savedNonRoot && (units.RetainEntryChecks() || unit != program.units.front().get()); };
    for (const auto& entry : unitChecks)
    {
        const bool retain = retainChecks(entry.unit);
        for (const auto& req : entry.constForReqs)
        {
            reqsByFn[req.fn].push_back(req);
            if (retain)
            {
                savedNonRoot->const_for_reqs.push_back(req);
            }
        }
        for (const auto& edge : entry.genericEdges)
        {
            edgesByFn[edge.caller].push_back(edge);
            if (retain)
            {
                savedNonRoot->generic_edges.push_back(edge);
            }
        }
        for (const auto& req : entry.staticAssertReqs)
        {
            if (retain)
            {
                savedNonRoot->static_assert_reqs.push_back(req);
            }
            else
            {
                assertsByFn[req.fn].push_back(&req);
            }
        }
    }
    if (!units.RootOnly() && savedNonRoot)
    {
        // Populate `assertsByFn` from `savedNonRoot->static_assert_reqs` ONLY after the
        // append loop completes so vector reallocation never invalidates pointers.
        for (const auto& req : savedNonRoot->static_assert_reqs)
        {
            assertsByFn[req.fn].push_back(&req);
        }
    }
    // Specialize any dual-kind (`Record` + `Enum`) default body per conformance unit into
    // single-kind helper templates so instantiation sees only matching `const for` arms and
    // private struct fields of `Self` remain visible to `T`'s own module.
    SpecializeDualKindDefaults(program, defaultConformanceUses, retainChecks, savedNonRoot, reqsByFn, edgesByFn,
                               assertsByFn, specStaticAsserts, pendingSpecStaticAsserts);
    if (!units.RootOnly() && savedNonRoot)
    {
        program.non_root_body_checks = savedNonRoot;
    }
    const auto bridge_bail = [](SemaBailKind bail)
    {
        if (bail != SemaBailKind::kNone)
        {
#if defined(__cpp_exceptions)
            // Wave R6e: remove once BodyScheduling.cpp checks SemaBailKind
            throw Stop{};
#endif
            return true;
        }
        return false;
    };
    if (bridge_bail(CheckDefaultConformanceUses(program, defaultConformanceUses, unitChecks, reqsByFn, edgesByFn,
                                                assertsByFn)))
    {
        return;
    }
    if (!assertsByFn.empty())
    {
        const VerdictBypassContext assertBypassCtx(program);
        if (bridge_bail(CheckConcreteStaticAsserts(program, assertsByFn, edgesByFn, &assertBypassCtx,
                                                   [&](const auto& checkCalls)
                                                   {
                                                       for (const auto& entry : unitChecks)
                                                       {
                                                           checkCalls(entry.concreteCalls);
                                                       }
                                                   })))
        {
            return;
        }
    }
    CheckConcreteCalls(program, reqsByFn, edgesByFn,
                       [&](const auto& pass)
                       {
                           for (const auto& entry : unitChecks)
                           {
                               pass.Check(entry.concreteCalls);
                               if (HasThreadBail())
                               {
                                   return;
                               }
                           }
                       });
    if (bridge_bail(CurrentThreadBail()))
    {
        return;
    }
    if (bridge_bail(CheckGenericCExports(program, units, unitChecks, edgesByFn)))
    {
        return;
    }
    if (!units.RootOnly() && savedNonRoot && !pendingSpecStaticAsserts.empty())
    {
        savedNonRoot->static_assert_reqs.insert(savedNonRoot->static_assert_reqs.end(),
                                                std::make_move_iterator(pendingSpecStaticAsserts.begin()),
                                                std::make_move_iterator(pendingSpecStaticAsserts.end()));
    }
}

auto CheckDirtyDeferredObligations(Program& program,
                                   std::span<const std::span<const ConcreteGenericCall>> concreteCallLists)
    -> SemaBailKind
{
    if (!program.non_root_body_checks)
    {
        return SemaBailKind::kNone;
    }
    const auto& savedNr = program.non_root_body_checks;
    ConstForRequirements reqsByFn;
    GenericCallEdges edgesByFn;
    StaticAssertMap assertsByFn;
    for (const auto& req : savedNr->const_for_reqs)
    {
        reqsByFn[req.fn].push_back(req);
    }
    for (const auto& edge : savedNr->generic_edges)
    {
        edgesByFn[edge.caller].push_back(edge);
    }
    for (const auto& req : savedNr->static_assert_reqs)
    {
        assertsByFn[req.fn].push_back(&req);
    }
    if (const auto bail = CheckConcreteStaticAsserts(program, assertsByFn, edgesByFn, nullptr,
                                                     [&](const auto& checkCalls)
                                                     {
                                                         for (const auto& calls : concreteCallLists)
                                                         {
                                                             checkCalls(calls);
                                                         }
                                                     });
        bail != SemaBailKind::kNone)
    {
        return bail;
    }
    CheckConcreteCalls(program, reqsByFn, edgesByFn,
                       [&](const auto& pass)
                       {
                           for (const auto& calls : concreteCallLists)
                           {
                               pass.Check(calls);
                               if (HasThreadBail())
                               {
                                   return;
                               }
                           }
                       });
    return CurrentThreadBail();
}

} // namespace crux
