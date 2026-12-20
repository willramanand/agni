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
#include "ir/builder.h"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Interface.hpp"
#include "model/LinkName.hpp"
#include "model/Module.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/generics/ConcreteCalls.hpp"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "sema/generics/Bindings.hpp"
#include "sema/generics/ConstEvaluation.hpp"
#include "sema/passes/DeclarationRecovery.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/passes/CSignatures.hpp"
#include "sema/passes/Units.hpp"
#include "sema/Reflection.hpp"
#include "sema/Substitution.hpp"
#include "source/SourceFile.hpp"

namespace Agni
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
        return SemaBailKind::None;
    }
    if (!openArgs)
    {
        for (const auto& arg : args)
        {
            if (TypeMentionsParameter(arg))
            {
                return SemaBailKind::None;
            }
        }
    }
    for (const ProgramStaticAssertReq* req : found->second)
    {
        const auto hooks = ConstGenericsOf(program, assertTypes, req->m_SiteModule);
        const auto outcome = const_eval::expression_in(
            *req->m_Condition, [&](const Expr& call) { return const_callee_of(program, call, false); }, hooks, fn, args);
        if (openArgs && (!outcome.error.empty() || !outcome.value))
        {
            continue;
        }
        if (!outcome.error.empty() || !outcome.value)
        {
            return FailNonThrowing(source, "E0835",
                                   where + ": static_assert condition is not a constant: " + req->m_Message, span);
        }
        if (*outcome.value == 0)
        {
            return FailNonThrowing(source, "E0835", where + ": static_assert failed: " + req->m_Message, span);
        }
    }
    return SemaBailKind::None;
}

auto CheckConcreteStaticAsserts(Program& program, const StaticAssertMap& assertsByFn,
                                const GenericCallEdges& edgesByFn, const VerdictBypassContext* bypass,
                                const std::function<void(const std::function<void(std::span<const ConcreteGenericCall>)>&)>& visit)
    -> SemaBailKind
{
    if (assertsByFn.empty())
    {
        return SemaBailKind::None;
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
                if (reachesAssert.count(edge.m_Callee) != 0)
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
    SemaBailKind bail = SemaBailKind::None;
    visit(
        [&](std::span<const ConcreteGenericCall> calls)
        {
            if (bail != SemaBailKind::None)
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
                        ++program.m_InstanceVerdictCheckerHits;
                        continue;
                    }
                    if (!program.m_VerifiedInstanceVerdicts.empty())
                    {
                        ++program.m_InstanceVerdictCheckerMisses;
                    }
                }
                // UA2: through the generic calls the instance makes (`outer<U>` calling
                // `needs_open<U>`), each substituted, as instantiation would.
                std::vector<std::pair<const Function*, std::vector<Type>>> worklist{{call.fn, call.args}};
                const auto outcome = RecoverNonThrowing(
                    *call.unit->m_Source,
                    [&]() -> SemaBailKind
                    {
                        for (size_t pos = 0; pos < worklist.size(); ++pos)
                        {
                            const auto [fn, curArgs] = worklist[pos];
                            std::string argsKey;
                            for (const auto& a : curArgs)
                            {
                                argsKey += DisplayType(a) + ',';
                            }
                            if (!visited.emplace(fn, argsKey).second)
                            {
                                continue;
                            }
                            if (const auto bail = CheckDeferredAssertsForFn(
                                    program, assertTypes, assertsByFn, *fn, curArgs, *call.unit->m_Source, call.call_span,
                                    "in call to '" + call.fn->m_Name + "'" +
                                        (fn == call.fn ? std::string() : " (through '" + fn->m_Name + "')"),
                                    false);
                                bail != SemaBailKind::None)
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
                                    if (reachesAssert.count(edge.m_Callee) == 0)
                                    {
                                        continue;
                                    }
                                    std::vector<Type> nextArgs;
                                    nextArgs.reserve(edge.m_Args.size());
                                    for (const auto& a : edge.m_Args)
                                    {
                                        nextArgs.push_back(SubstituteGeneric(program, *fn, a, bound));
                                    }
                                    worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                                }
                            }
                            return SemaBailKind::None;
                        });
                if (outcome.bail != SemaBailKind::None)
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
        out->m_Kind = src->m_Kind;
        out->m_Span = src->m_Span;
        out->m_Name = src->m_Name;
        out->m_StructType = src->m_StructType;
        out->m_Entries.reserve(src->m_Entries.size());
        for (const auto& entry : src->m_Entries)
        {
            out->m_Entries.push_back(MatchPattern::Entry{entry.m_Key, entry.m_Span, clonePat(entry.m_Sub.get())});
        }
        out->m_BoolVal = src->m_BoolVal;
        out->m_Arity = src->m_Arity;
        out->m_Rest = src->m_Rest;
        return out;
    };
    std::function<E(const Expr&, bool)> cloneExpr = [&](const Expr& src, bool keepRecord) -> E
    {
        auto out = MakeExpr();
        out->m_Kind = src.m_Kind;
        out->m_Span = src.m_Span;
        out->m_Text = src.m_Text;
        out->m_Args.reserve(src.m_Args.size());
        for (const auto& a : src.m_Args)
        {
            out->m_Args.push_back(a ? cloneExpr(*a, keepRecord) : nullptr);
        }
        out->m_Arms.reserve(src.m_Arms.size());
        for (const auto& arm : src.m_Arms)
        {
            if (!arm)
            {
                out->m_Arms.push_back(nullptr);
                continue;
            }
            auto a = MakeMatchArm();
            a->m_Span = arm->m_Span;
            a->m_Variant = arm->m_Variant;
            a->m_Fields = arm->m_Fields;
            a->m_Bindings = arm->m_Bindings;
            a->m_FieldIndices = arm->m_FieldIndices;
            a->m_Symbols = arm->m_Symbols;
            a->m_Types = arm->m_Types;
            a->m_VariantIndex = arm->m_VariantIndex;
            a->m_Wildcard = arm->m_Wildcard;
            a->m_Terminates = arm->m_Terminates;
            a->m_Positional = arm->m_Positional;
            a->m_IsStructPattern = arm->m_IsStructPattern;
            a->m_OrGroup = arm->m_OrGroup;
            a->m_Alternatives.reserve(arm->m_Alternatives.size());
            for (const auto& alt : arm->m_Alternatives)
            {
                MatchArm::PatternAlternative copy;
                copy.m_Span = alt.m_Span;
                copy.m_Variant = alt.m_Variant;
                copy.m_Fields = alt.m_Fields;
                copy.m_Bindings = alt.m_Bindings;
                copy.m_Positional = alt.m_Positional;
                copy.m_PayloadPatterns.reserve(alt.m_PayloadPatterns.size());
                for (const auto& pp : alt.m_PayloadPatterns)
                {
                    copy.m_PayloadPatterns.push_back(clonePat(pp.get()));
                }
                a->m_Alternatives.push_back(std::move(copy));
            }
            a->m_Values.reserve(arm->m_Values.size());
            for (const auto& vp : arm->m_Values)
            {
                MatchValuePattern copy;
                copy.m_Low = vp.m_Low ? cloneExpr(*vp.m_Low, keepRecord) : nullptr;
                copy.m_High = vp.m_High ? cloneExpr(*vp.m_High, keepRecord) : nullptr;
                copy.m_Span = vp.m_Span;
                copy.m_Exclusive = vp.m_Exclusive;
                a->m_Values.push_back(std::move(copy));
            }
            a->m_Pattern = clonePat(arm->m_Pattern.get());
            a->m_PayloadPatterns.reserve(arm->m_PayloadPatterns.size());
            for (const auto& pp : arm->m_PayloadPatterns)
            {
                a->m_PayloadPatterns.push_back(clonePat(pp.get()));
            }
            a->m_FieldPaths = arm->m_FieldPaths;
            a->m_FieldTests = arm->m_FieldTests;
            a->m_DropPaths = arm->m_DropPaths;
            a->m_TargetConditions = arm->m_TargetConditions;
            a->m_Guard = arm->m_Guard ? cloneExpr(*arm->m_Guard, keepRecord) : nullptr;
            a->m_Expr = arm->m_Expr ? cloneExpr(*arm->m_Expr, keepRecord) : nullptr;
            out->m_Arms.push_back(std::move(a));
        }
        out->m_Count = src.m_Count;
        out->m_Type = src.m_Type;
        out->m_CastType = src.m_CastType;
        out->m_Constant = src.m_Constant;
        out->m_FloatingConstant = src.m_FloatingConstant;
        out->m_Symbol = src.m_Symbol;
        out->m_DynSlot = src.m_DynSlot;
        out->m_Parenthesized = src.m_Parenthesized;
        out->m_RawValueRead = src.m_RawValueRead;
        out->m_RangeIndex = src.m_RangeIndex;
        out->m_RestDefaults = src.m_RestDefaults;
        out->m_Literal = src.m_Literal;
        out->m_TypeArgsOnType = src.m_TypeArgsOnType;
        out->m_SelfSpelled = src.m_SelfSpelled;
        out->m_ParamsPack = src.m_ParamsPack;
        out->m_TreeDepth = src.m_TreeDepth;
        out->m_ModuleSegments = src.m_ModuleSegments;
        out->m_TypeArgs = src.m_TypeArgs;
        out->m_InstanceCall = src.m_InstanceCall;
        out->m_LinkName = src.m_LinkName;
        out->m_BoundInterface = src.m_BoundInterface;
        out->m_DynInterface = src.m_DynInterface;
        out->m_DynSlotCalls = src.m_DynSlotCalls;
        out->m_BoundArguments = src.m_BoundArguments;
        out->m_BorrowSource = src.m_BorrowSource;
        out->m_BorrowField = src.m_BorrowField;
        out->m_BorrowSourcesMore = src.m_BorrowSourcesMore;
        out->m_PackedAlign = src.m_PackedAlign;
        out->m_BitWidth = src.m_BitWidth;
        out->m_StoreInto = src.m_StoreInto;
        out->m_Wrap = src.m_Wrap;
        out->m_BorrowCarried = src.m_BorrowCarried;
        out->m_IsPlace = src.m_IsPlace;
        out->m_MutablePlace = src.m_MutablePlace;
        out->m_RedundantCast = src.m_RedundantCast;
        out->m_UnionMember = src.m_UnionMember;
        out->m_Terminates = src.m_Terminates;
        out->m_StatementMatch = src.m_StatementMatch;
        out->m_OperandsFirst = src.m_OperandsFirst;
        out->m_FreshLoan = src.m_FreshLoan;
        out->m_CarriedView = src.m_CarriedView;
        out->m_StoreResult = src.m_StoreResult;
        out->m_MovesOpaqueInputs = src.m_MovesOpaqueInputs;
        out->m_ScopedSpawn = src.m_ScopedSpawn;
        out->m_Interpolation = src.m_Interpolation;
        out->m_Prechecked = src.m_Prechecked;
        out->m_ResultConstructor = src.m_ResultConstructor;
        out->m_LayoutQuery = src.m_LayoutQuery;
        out->m_EmbedPending = src.m_EmbedPending;
        out->m_FieldNames = src.m_FieldNames;
        out->m_FieldIndices = src.m_FieldIndices;
        return out;
    };
    std::function<S(const Stmt&, bool)> cloneStmt = [&](const Stmt& src, bool keepRecord) -> S
    {
        auto out = MakeStmt();
        out->m_Kind = src.m_Kind;
        out->m_MutableBinding = src.m_MutableBinding;
        out->m_ValueFirst = src.m_ValueFirst;
        out->m_UnsafeBlock = src.m_UnsafeBlock;
        out->m_IfLetPattern = src.m_IfLetPattern;
        out->m_RangeFor = src.m_RangeFor;
        out->m_ForIn = src.m_ForIn;
        out->m_ForExclusive = src.m_ForExclusive;
        out->m_ForEnumerate = src.m_ForEnumerate;
        out->m_DestructurePart = src.m_DestructurePart;
        out->m_DestructureEnd = src.m_DestructureEnd;
        out->m_ConsumeSelf = src.m_ConsumeSelf;
        out->m_AsyncLet = src.m_AsyncLet;
        out->m_Symbol = src.m_Symbol;
        out->m_LoopDepth = src.m_LoopDepth;
        out->m_Span = src.m_Span;
        out->m_Name = src.m_Name;
        out->m_Op = src.m_Op;
        out->m_Label = src.m_Label;
        out->m_Destructure = src.m_Destructure;
        out->m_ConstFor = src.m_ConstFor;
        out->m_Annotation = src.m_Annotation;
        out->m_Type = src.m_Type;
        out->m_Expr = src.m_Expr ? cloneExpr(*src.m_Expr, keepRecord) : nullptr;
        out->m_Condition = src.m_Condition ? cloneExpr(*src.m_Condition, keepRecord) : nullptr;
        out->m_Place = src.m_Place ? cloneExpr(*src.m_Place, keepRecord) : nullptr;
        if (out->m_Expr && !src.m_Expr->m_Arms.empty())
        {
            for (size_t i = 0; i < src.m_Expr->m_Arms.size(); ++i)
            {
                if (src.m_Expr->m_Arms[i] && src.m_Expr->m_Arms[i]->m_Body && out->m_Expr->m_Arms[i])
                {
                    out->m_Expr->m_Arms[i]->m_Body = cloneStmt(*src.m_Expr->m_Arms[i]->m_Body, keepRecord);
                }
            }
        }
        out->m_Statements.reserve(src.m_Statements.size());
        for (const auto& sub : src.m_Statements)
        {
            if (!sub)
            {
                continue;
            }
            if (sub->m_Kind == Stmt::Kind::ConstFor && sub->m_ConstFor &&
                !matchesTargetKind(sub->m_ConstFor->m_Kind, keepRecord))
            {
                continue;
            }
            out->m_Statements.push_back(cloneStmt(*sub, keepRecord));
        }
        auto cloneSub = [&](const S& child) -> S
        {
            if (!child)
            {
                return nullptr;
            }
            if (child->m_Kind == Stmt::Kind::ConstFor && child->m_ConstFor &&
                !matchesTargetKind(child->m_ConstFor->m_Kind, keepRecord))
            {
                auto empty = MakeStmt();
                empty->m_Kind = Stmt::Kind::Block;
                empty->m_Span = child->m_Span;
                empty->m_Type = Type{"void"};
                return empty;
            }
            return cloneStmt(*child, keepRecord);
        };
        out->m_Body = cloneSub(src.m_Body);
        out->m_Otherwise = cloneSub(src.m_Otherwise);
        out->m_Init = cloneSub(src.m_Init);
        out->m_Increment = cloneSub(src.m_Increment);
        return out;
    };
    // Fix MatchArm::body cloning for MatchPattern value lists and nested expressions if
    // MatchArm appears inside expr->arms of any statement's expr/condition/place:
    std::function<void(Expr&, const Expr&, bool)> fixMatchBodies = [&](Expr& dst, const Expr& src, bool keepRecord)
    {
        for (size_t i = 0; i < src.m_Args.size() && i < dst.m_Args.size(); ++i)
        {
            if (src.m_Args[i] && dst.m_Args[i])
            {
                fixMatchBodies(*dst.m_Args[i], *src.m_Args[i], keepRecord);
            }
        }
        for (size_t i = 0; i < src.m_Arms.size() && i < dst.m_Arms.size(); ++i)
        {
            if (src.m_Arms[i] && dst.m_Arms[i])
            {
                if (src.m_Arms[i]->m_Guard && dst.m_Arms[i]->m_Guard)
                {
                    fixMatchBodies(*dst.m_Arms[i]->m_Guard, *src.m_Arms[i]->m_Guard, keepRecord);
                }
                if (src.m_Arms[i]->m_Expr && dst.m_Arms[i]->m_Expr)
                {
                    fixMatchBodies(*dst.m_Arms[i]->m_Expr, *src.m_Arms[i]->m_Expr, keepRecord);
                }
                if (src.m_Arms[i]->m_Body && !dst.m_Arms[i]->m_Body)
                {
                    dst.m_Arms[i]->m_Body = cloneStmt(*src.m_Arms[i]->m_Body, keepRecord);
                }
            }
        }
    };
    std::function<void(Stmt&, const Stmt&, bool)> fixStmtMatches = [&](Stmt& dst, const Stmt& src, bool keepRecord)
    {
        if (src.m_Expr && dst.m_Expr)
        {
            fixMatchBodies(*dst.m_Expr, *src.m_Expr, keepRecord);
        }
        if (src.m_Condition && dst.m_Condition)
        {
            fixMatchBodies(*dst.m_Condition, *src.m_Condition, keepRecord);
        }
        if (src.m_Place && dst.m_Place)
        {
            fixMatchBodies(*dst.m_Place, *src.m_Place, keepRecord);
        }
        size_t di = 0;
        for (const auto& sub : src.m_Statements)
        {
            if (!sub || (sub->m_Kind == Stmt::Kind::ConstFor && sub->m_ConstFor &&
                         !matchesTargetKind(sub->m_ConstFor->m_Kind, keepRecord)))
            {
                continue;
            }
            if (di < dst.m_Statements.size() && dst.m_Statements[di])
            {
                fixStmtMatches(*dst.m_Statements[di], *sub, keepRecord);
            }
            ++di;
        }
        if (src.m_Body && dst.m_Body &&
            !(src.m_Body->m_Kind == Stmt::Kind::ConstFor && src.m_Body->m_ConstFor &&
              !matchesTargetKind(src.m_Body->m_ConstFor->m_Kind, keepRecord)))
        {
            fixStmtMatches(*dst.m_Body, *src.m_Body, keepRecord);
        }
        if (src.m_Otherwise && dst.m_Otherwise &&
            !(src.m_Otherwise->m_Kind == Stmt::Kind::ConstFor && src.m_Otherwise->m_ConstFor &&
              !matchesTargetKind(src.m_Otherwise->m_ConstFor->m_Kind, keepRecord)))
        {
            fixStmtMatches(*dst.m_Otherwise, *src.m_Otherwise, keepRecord);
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
        if (tmpl && tmpl->m_Body && tmpl->m_DefaultNeedsRecord && tmpl->m_DefaultNeedsEnum)
        {
            const bool rec = is_meta_record(program, use.m_Target);
            const bool en = is_meta_enum(program, use.m_Target);
            if (rec || en)
            {
                const bool keepRecord = rec;
                auto& specSlot = specialized[{use.m_Unit, tmpl, keepRecord}];
                if (!specSlot)
                {
                    AstArenaScope arenaScope(EnsureArena(use.m_Unit->m_Module).get());
                    auto spec = std::make_unique<Function>();
                    spec->m_Name = tmpl->m_Name + (keepRecord ? "$rec" : "$enum");
                    spec->m_LinkName = "crux_fn_" + use.m_Unit->m_Module.m_Name + "$$spec$" +
                                      (use.m_Interface ? use.m_Interface->m_ModuleName : std::string{}) + '$' +
                                      (use.m_Interface ? use.m_Interface->m_Name : std::string{}) + '.' + use.m_Method +
                                      (keepRecord ? "$rec" : "$enum");
                    spec->m_PublicSymbol = true;
                    spec->m_UnsafeFunction = tmpl->m_UnsafeFunction;
                    spec->m_Receiver = tmpl->m_Receiver;
                    spec->m_DefaultNeedsRecord = keepRecord;
                    spec->m_DefaultNeedsEnum = !keepRecord;
                    spec->m_Generics = tmpl->m_Generics;
                    spec->m_Parameters = tmpl->m_Parameters;
                    spec->m_Result = tmpl->m_Result;
                    spec->m_NeverResult = tmpl->m_NeverResult;
                    spec->m_BorrowFrom = tmpl->m_BorrowFrom;
                    spec->m_BorrowFromMore = tmpl->m_BorrowFromMore;
                    spec->m_BorrowFromFields = tmpl->m_BorrowFromFields;
                    spec->m_BorrowSource = tmpl->m_BorrowSource;
                    spec->m_BorrowSourcesMore = tmpl->m_BorrowSourcesMore;
                    spec->m_BorrowField = tmpl->m_BorrowField;
                    spec->m_BorrowCarried = tmpl->m_BorrowCarried;
                    spec->m_StoreInto = tmpl->m_StoreInto;
                    spec->m_Body = cloneStmt(*tmpl->m_Body, keepRecord);
                    fixStmtMatches(*spec->m_Body, *tmpl->m_Body, keepRecord);
                    spec->m_Span = {};
                    spec->m_Body->m_Span = {};
                    specSlot = spec.get();
                    use.m_Unit->m_Module.m_SynthesizedMethods.push_back(std::move(spec));
                    const bool saveNr = retainChecks(use.m_Unit);
                    if (const auto it = reqsByFn.find(tmpl); it != reqsByFn.end())
                    {
                        auto origReqs = it->second;
                        for (const auto& req : origReqs)
                        {
                            if (req.m_Target.m_Form == Type::Form::Parameter && req.m_Target.m_Name == "Self" &&
                                req.m_IsEnum != !keepRecord)
                            {
                                continue;
                            }
                            ProgramConstForReq sreq = req;
                            sreq.m_Fn = specSlot;
                            if (req.m_Target.m_Form == Type::Form::Parameter && req.m_Target.m_Name == "Self")
                            {
                                sreq.m_SiteModule = use.m_Unit->m_Module.m_Name;
                            }
                            reqsByFn[specSlot].push_back(sreq);
                            if (saveNr)
                            {
                                savedNonRoot->m_ConstForReqs.push_back(std::move(sreq));
                            }
                        }
                    }
                    if (const auto it = edgesByFn.find(tmpl); it != edgesByFn.end())
                    {
                        auto origEdges = it->second;
                        for (const auto& edge : origEdges)
                        {
                            ProgramGenericCallEdge sedge = edge;
                            sedge.m_Caller = specSlot;
                            edgesByFn[specSlot].push_back(sedge);
                            if (saveNr)
                            {
                                savedNonRoot->m_GenericEdges.push_back(std::move(sedge));
                            }
                        }
                    }
                    if (const auto it = assertsByFn.find(tmpl); it != assertsByFn.end())
                    {
                        auto origAsserts = it->second;
                        for (const ProgramStaticAssertReq* sa : origAsserts)
                        {
                            ProgramStaticAssertReq ssa = *sa;
                            ssa.m_Fn = specSlot;
                            specStaticAsserts.push_back(std::make_unique<ProgramStaticAssertReq>(ssa));
                            assertsByFn[specSlot].push_back(specStaticAsserts.back().get());
                            if (saveNr)
                            {
                                pendingSpecStaticAsserts.push_back(std::move(ssa));
                            }
                        }
                    }
                }
                if (use.m_Synthesized->m_Body && !use.m_Synthesized->m_Body->m_Statements.empty() &&
                    use.m_Synthesized->m_Body->m_Statements[0]->m_Expr)
                {
                    auto& top = use.m_Synthesized->m_Body->m_Statements[0]->m_Expr;
                    Expr& call = top->m_Kind == Expr::Kind::Await && !top->m_Args.empty() ? *top->m_Args[0] : *top;
                    call.m_Text = specSlot->m_Name;
                    if (call.m_InstanceCall)
                    {
                        auto nextIc = std::make_shared<InstanceCall>(*call.m_InstanceCall);
                        nextIc->m_Generic = specSlot;
                        if (!TypeMentionsParameter(use.m_Target))
                        {
                            call.m_LinkName = InstanceLinkName(specSlot->m_LinkName, nextIc->m_Args);
                        }
                        call.m_InstanceCall = std::move(nextIc);
                    }
                    if (top->m_Kind == Expr::Kind::Await && specSlot->m_AsyncPoll && top->m_InstanceCall)
                    {
                        auto pollIc = std::make_shared<InstanceCall>(*top->m_InstanceCall);
                        pollIc->m_Generic = specSlot->m_AsyncPoll;
                        if (!TypeMentionsParameter(use.m_Target))
                        {
                            top->m_LinkName = InstanceLinkName(specSlot->m_AsyncPoll->m_LinkName, pollIc->m_Args);
                        }
                        top->m_InstanceCall = std::move(pollIc);
                    }
                }
            }
        }
        if (!use.m_Synthesized->m_Generics.empty() && use.m_Synthesized->m_Body &&
            !use.m_Synthesized->m_Body->m_Statements.empty() && use.m_Synthesized->m_Body->m_Statements[0]->m_Expr)
        {
            const auto& top = use.m_Synthesized->m_Body->m_Statements[0]->m_Expr;
            Expr& call = top->m_Kind == Expr::Kind::Await && !top->m_Args.empty() ? *top->m_Args[0] : *top;
            if (call.m_InstanceCall && call.m_InstanceCall->m_Generic)
            {
                ProgramGenericCallEdge edge{use.m_Synthesized, call.m_InstanceCall->m_Generic, call.m_InstanceCall->m_Args};
                edgesByFn[use.m_Synthesized].push_back(edge);
                if (retainChecks(use.m_Unit))
                {
                    savedNonRoot->m_GenericEdges.push_back(std::move(edge));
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
        return SemaBailKind::None;
    }
    lowering::IrTypes assertTypes;
    auto exprMentionsParam = [](const auto& selfT, const Type& t, std::string_view pname) -> bool
    {
        if (t.m_Form == Type::Form::Parameter && t.m_Name == pname)
        {
            return true;
        }
        if ((t.m_Element && selfT(selfT, *t.m_Element, pname)) || (t.m_Error && selfT(selfT, *t.m_Error, pname)))
        {
            return true;
        }
        if (t.m_Args)
        {
            for (const auto& a : *t.m_Args)
            {
                if (selfT(selfT, a.m_Type, pname))
                {
                    return true;
                }
            }
        }
        if (t.m_Params)
        {
            for (const auto& p : *t.m_Params)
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
            for (const auto& uptr : program.m_Units)
            {
                if (!uptr)
                {
                    continue;
                }
                for (const auto& f : uptr->m_Module.m_Functions)
                {
                    if (!f.m_LinkName.empty())
                    {
                        fnByLinkName.emplace(f.m_LinkName, &f);
                    }
                }
                for (const auto& f : uptr->m_Module.m_SynthesizedMethods)
                {
                    if (f && !f->m_LinkName.empty())
                    {
                        fnByLinkName.emplace(f->m_LinkName, f.get());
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
        if (!tmpl.m_Body)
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
            if ((e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall) && e.m_InstanceCall && e.m_InstanceCall->m_Generic)
            {
                const Function& callee = *e.m_InstanceCall->m_Generic;
                const size_t offset =
                    (e.m_Kind == Expr::Kind::MethodCall && e.m_Args.size() == callee.m_Parameters.size() + 1) ? 1 : 0;
                for (size_t i = 0; i + offset < e.m_Args.size() && i < callee.m_Parameters.size(); ++i)
                {
                    if (!e.m_Args[i + offset])
                    {
                        continue;
                    }
                    if (isPurePname(e.m_Args[i + offset]->m_Type))
                    {
                        const Type expected = SubstituteGeneric(program, callee, callee.m_Parameters[i].m_Type,
                                                                [&]
                                                                {
                                                                    std::vector<std::optional<Type>> b;
                                                                    b.reserve(e.m_InstanceCall->m_Args.size());
                                                                    for (const auto& a : e.m_InstanceCall->m_Args)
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
            else if (e.m_Kind == Expr::Kind::Call || e.m_Kind == Expr::Kind::MethodCall)
            {
                if (const Function* callee = findFnByLink(e.m_LinkName.Str()))
                {
                    const size_t offset =
                        (e.m_Kind == Expr::Kind::MethodCall && e.m_Args.size() == callee->m_Parameters.size() + 1) ? 1 : 0;
                    for (size_t i = 0; i + offset < e.m_Args.size() && i < callee->m_Parameters.size(); ++i)
                    {
                        if (e.m_Args[i + offset] && typesEquate(e.m_Args[i + offset]->m_Type, callee->m_Parameters[i].m_Type))
                        {
                            found = true;
                            return;
                        }
                    }
                }
            }
            if (e.m_Kind == Expr::Kind::Binary && e.m_Args.size() == 2 && e.m_Args[0] && e.m_Args[1] &&
                typesEquate(e.m_Args[0]->m_Type, e.m_Args[1]->m_Type))
            {
                found = true;
                return;
            }
            if (e.m_Kind == Expr::Kind::ArrayLiteral || e.m_Kind == Expr::Kind::ArrayRepeat)
            {
                const Type elem = e.m_Type.m_Element ? *e.m_Type.m_Element : e.m_Type;
                for (const auto& a : e.m_Args)
                {
                    if (a && typesEquate(elem, a->m_Type))
                    {
                        found = true;
                        return;
                    }
                }
            }
            if (e.m_Kind == Expr::Kind::Match)
            {
                for (const auto& arm : e.m_Arms)
                {
                    if (arm && arm->m_Expr && typesEquate(e.m_Type, arm->m_Expr->m_Type))
                    {
                        found = true;
                        return;
                    }
                }
            }
            for (const auto& a : e.m_Args)
            {
                if (a)
                {
                    visitEx(*a);
                }
            }
            for (const auto& arm : e.m_Arms)
            {
                if (arm && arm->m_Guard)
                {
                    visitEx(*arm->m_Guard);
                }
                if (arm && arm->m_Expr)
                {
                    visitEx(*arm->m_Expr);
                }
            }
        };
        std::function<void(const Stmt&)> visitSt = [&](const Stmt& st)
        {
            if (found)
            {
                return;
            }
            if (st.m_Kind == Stmt::Kind::Binding && st.m_Expr && typesEquate(st.m_Type, st.m_Expr->m_Type))
            {
                found = true;
                return;
            }
            if (st.m_Kind == Stmt::Kind::Assign && st.m_Place && st.m_Expr && typesEquate(st.m_Place->m_Type, st.m_Expr->m_Type))
            {
                found = true;
                return;
            }
            if (st.m_Kind == Stmt::Kind::Return && st.m_Expr && typesEquate(tmpl.m_Result, st.m_Expr->m_Type))
            {
                found = true;
                return;
            }
            for (const E* ep : {&st.m_Expr, &st.m_Condition, &st.m_Place})
            {
                if (*ep)
                {
                    visitEx(**ep);
                }
            }
            if (st.m_Expr)
            {
                for (const auto& arm : st.m_Expr->m_Arms)
                {
                    if (arm && arm->m_Body)
                    {
                        visitSt(*arm->m_Body);
                    }
                }
            }
            for (const auto& sub : st.m_Statements)
            {
                if (sub)
                {
                    visitSt(*sub);
                }
            }
            for (const S* sp : {&st.m_Body, &st.m_Otherwise, &st.m_Init, &st.m_Increment})
            {
                if (*sp)
                {
                    visitSt(**sp);
                }
            }
        };
        visitSt(*tmpl.m_Body);
        return found;
    };
    for (const auto& use : defaultConformanceUses)
    {
        if (use.m_Interface && use.m_DefaultTemplate)
        {
            bool failedRhsSelf = false;
            const auto outcome = RecoverNonThrowing(
                *use.m_Unit->m_Source,
                [&]() -> SemaBailKind
                {
                    for (size_t k = 0; k < use.m_Interface->m_Generics.size() && k < use.m_InterfaceArgs.size(); ++k)
                    {
                        const auto& gp = use.m_Interface->m_Generics[k];
                        if (gp.m_DefaultType && gp.m_DefaultType->m_Name == "Self" &&
                            use.m_InterfaceArgs[k] != use.m_Target &&
                            defaultParamEquatesSelf(*use.m_DefaultTemplate, gp.m_Name))
                        {
                            failedRhsSelf = true;
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0413",
                                                   DisplayType(use.m_Target) + " impl " + use.m_Interface->m_Name +
                                                       "<" + DisplayType(use.m_InterfaceArgs[k]) +
                                                       "> cannot inherit default '" + use.m_Method +
                                                       "' (requires " + gp.m_Name + " == Self); define `fn " +
                                                       DisplayType(use.m_Target) + '.' + use.m_Method +
                                                       "` explicitly",
                                                   use.m_Span);
                        }
                    }
                    return SemaBailKind::None;
                });
            if (outcome.bail != SemaBailKind::None)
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
                *use.m_Unit->m_Source,
                [&]() -> SemaBailKind
                {
                    return CheckDeferredAssertsForFn(program, assertTypes, assertsByFn, *use.m_DefaultTemplate,
                                                     openArgs, *use.m_Unit->m_Source, use.m_Span,
                                                     "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                         use.m_Interface->m_Name,
                                                     true);
                });
            if (outcome.bail != SemaBailKind::None)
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
            *use.m_Unit->m_Source,
            [&]() -> SemaBailKind
            {
                for (size_t pos = 0; pos < worklist.size(); ++pos)
                {
                    const auto [fn, curArgs] = worklist[pos];
                    std::string argsKey;
                    for (const auto& a : curArgs)
                    {
                        argsKey += DisplayType(a) + ',';
                    }
                    if (!visited.emplace(fn, argsKey).second)
                    {
                        continue;
                    }
                    const bool bothKinds = fn->m_DefaultNeedsRecord && fn->m_DefaultNeedsEnum;
                    if (bothKinds)
                    {
                        if (!curArgs.empty() && !is_meta_record(program, curArgs[0]) &&
                            !is_meta_enum(program, curArgs[0]) && !TypeMentionsParameter(curArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                   "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                       use.m_Interface->m_Name + ": type " + DisplayType(curArgs[0]) +
                                                       " does not implement meta::Record or meta::Enum (expected "
                                                       "a `struct`, `c struct`, or `enum`)",
                                                   use.m_Span);
                        }
                    }
                    else
                    {
                        if (fn->m_DefaultNeedsRecord && !curArgs.empty() && !TypeMentionsParameter(curArgs[0]) &&
                            !is_meta_record(program, curArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                   "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                       use.m_Interface->m_Name + ": type " + DisplayType(curArgs[0]) +
                                                       " does not implement meta::Record "
                                                       "(expected a `struct` or `c struct`)",
                                                   use.m_Span);
                        }
                        if (fn->m_DefaultNeedsEnum && !curArgs.empty() && !TypeMentionsParameter(curArgs[0]) &&
                            !is_meta_enum(program, curArgs[0]))
                        {
                            return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                   "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                       use.m_Interface->m_Name + ": type " + DisplayType(curArgs[0]) +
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
                            const Type subTarget = SubstituteGeneric(program, *fn, req.m_Target, bound);
                            if (TypeMentionsParameter(subTarget))
                            {
                                continue;
                            }
                            if (bothKinds && fn == use.m_DefaultTemplate && req.m_Target.m_Form == Type::Form::Parameter &&
                                req.m_Target.m_Name == "Self")
                            {
                                if (req.m_IsEnum && is_meta_record(program, subTarget))
                                {
                                    continue;
                                }
                                if (!req.m_IsEnum && is_meta_enum(program, subTarget))
                                {
                                    continue;
                                }
                            }
                            if (req.m_IsEnum)
                            {
                                if (!is_meta_enum(program, subTarget))
                                {
                                    return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                           "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                               use.m_Interface->m_Name + ": type " +
                                                               DisplayType(subTarget) +
                                                               " does not implement meta::Enum (expected an "
                                                               "`enum`)",
                                                           use.m_Span);
                                }
                                CheckConstForTarget(program, req, subTarget, *use.m_Unit->m_Source, use.m_Span,
                                                    [&] {
                                                        return "in conformance " + DisplayType(use.m_Target) +
                                                               " impl " + use.m_Interface->m_Name;
                                                    });
                                continue;
                            }
                            if (!is_meta_record(program, subTarget))
                            {
                                return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                       "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                           use.m_Interface->m_Name + ": type " +
                                                           DisplayType(subTarget) +
                                                           " does not implement meta::Record (expected a "
                                                           "`struct` or `c struct`)",
                                                       use.m_Span);
                            }
                            const std::string& siteMod =
                                (fn->m_DefaultBodyTemplate && bothKinds && use.m_Unit) ? use.m_Unit->m_Module.m_Name
                                                                                       : req.m_SiteModule;
                            CheckConstForTarget(
                                program, req, subTarget, *use.m_Unit->m_Source, use.m_Span,
                                [&]
                                {
                                    return "in conformance " + DisplayType(use.m_Target) + " impl " +
                                           use.m_Interface->m_Name;
                                },
                                siteMod);
                        }
                    }
                    if (const auto bail = CheckDeferredAssertsForFn(
                            program, assertTypes, assertsByFn, *fn, curArgs, *use.m_Unit->m_Source, use.m_Span,
                            "in conformance " + DisplayType(use.m_Target) + " impl " + use.m_Interface->m_Name, false);
                        bail != SemaBailKind::None)
                    {
                        return bail;
                    }
                    if (const auto foundEdges = edgesByFn.find(fn); foundEdges != edgesByFn.end())
                    {
                        for (const auto& edge : foundEdges->second)
                        {
                            std::vector<Type> nextArgs;
                            nextArgs.reserve(edge.m_Args.size());
                            for (const auto& a : edge.m_Args)
                            {
                                nextArgs.push_back(SubstituteGeneric(program, *fn, a, bound));
                            }
                            for (size_t k = 0; k < nextArgs.size() && k < edge.m_Callee->m_Generics.size(); ++k)
                            {
                                if (edge.m_Callee->m_Generics[k].m_RecordBound && !TypeMentionsParameter(nextArgs[k]) &&
                                    !is_meta_record(program, nextArgs[k]))
                                {
                                    return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                           "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                               use.m_Interface->m_Name + ": type " +
                                                               DisplayType(nextArgs[k]) +
                                                               " does not implement meta::Record (expected a "
                                                               "`struct` or `c struct`)",
                                                           use.m_Span);
                                }
                                if (edge.m_Callee->m_Generics[k].m_EnumBound && !TypeMentionsParameter(nextArgs[k]) &&
                                    !is_meta_enum(program, nextArgs[k]))
                                {
                                    return FailNonThrowing(*use.m_Unit->m_Source, "E0102",
                                                           "in conformance " + DisplayType(use.m_Target) + " impl " +
                                                               use.m_Interface->m_Name + ": type " +
                                                               DisplayType(nextArgs[k]) +
                                                               " does not implement meta::Enum (expected an "
                                                               "`enum`)",
                                                           use.m_Span);
                                }
                            }
                            worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                        }
                    }
                }
                return SemaBailKind::None;
            });
        if (outcome.bail != SemaBailKind::None)
        {
            return outcome.bail;
        }
    }
    return SemaBailKind::None;
}

auto CheckGenericCExports(Program& program, const PhaseUnits& units, std::span<const DeferredUnitChecks> unitChecks,
                          const GenericCallEdges& edgesByFn) -> SemaBailKind
{
    // L7.9 Part 2: validate concrete instantiations of generic `export C fn`s and reject
    // uninstantiated ones cleanly with E0609.
    std::unordered_set<const Function*> genericCExports;
    for (size_t index : units.DependencyOrder())
    {
        for (const auto& f : program.m_Units[index]->m_Module.m_Functions)
        {
            if (f.m_CAbi == Function::CAbi::Export && !f.m_Generics.empty() && !f.m_Poisoned)
            {
                genericCExports.insert(&f);
            }
        }
    }
    if (genericCExports.empty())
    {
        return SemaBailKind::None;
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
                if (reachesCExport.contains(edge.m_Callee))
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
                *call.unit->m_Source,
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
                            argsKey += DisplayType(a) + ',';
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
                            for (const auto& p : fn->m_Parameters)
                            {
                                Type sub = SubstituteGeneric(program, *fn, p.m_Type, bound);
                                if (TypeMentionsParameter(sub))
                                {
                                    allConcrete = false;
                                }
                                else if (const auto bail = CheckCSignatureType(program, *call.unit, fn->m_Abi, sub, sub,
                                                                               call.call_span, false);
                                         bail != SemaBailKind::None)
                                {
                                    return bail;
                                }
                            }
                            const Type subRes = SubstituteGeneric(program, *fn, fn->m_Result, bound);
                            if (TypeMentionsParameter(subRes))
                            {
                                allConcrete = false;
                            }
                            else if (const auto bail = CheckCSignatureType(program, *call.unit, fn->m_Abi, subRes, subRes,
                                                                           call.call_span, true);
                                     bail != SemaBailKind::None)
                            {
                                return bail;
                            }
                            if (allConcrete)
                            {
                                if (const auto bail = CheckCallingConventionNonThrowing(program, *call.unit->m_Source,
                                                                                        fn->m_Abi, call.call_span);
                                    bail != SemaBailKind::None)
                                {
                                    return bail;
                                }
                            }
                        }
                        if (const auto foundEdges = edgesByFn.find(fn); foundEdges != edgesByFn.end())
                        {
                            for (const auto& edge : foundEdges->second)
                            {
                                if (!reachesCExport.contains(edge.m_Callee))
                                {
                                    continue;
                                }
                                std::vector<Type> nextArgs;
                                nextArgs.reserve(edge.m_Args.size());
                                for (const auto& a : edge.m_Args)
                                {
                                    nextArgs.push_back(SubstituteGeneric(program, *fn, a, bound));
                                }
                                worklist.emplace_back(edge.m_Callee, std::move(nextArgs));
                            }
                        }
                    }
                    return SemaBailKind::None;
                });
            if (outcome.bail != SemaBailKind::None)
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
        for (const auto& f : unit.m_Module.m_Functions)
        {
            if (genericCExports.contains(&f) && !seenCExports.contains(&f))
            {
                const auto outcome = RecoverNonThrowing(
                    *unit.m_Source,
                    [&]() -> SemaBailKind
                    {
                        return FailNonThrowing(*unit.m_Source, "E0609",
                                               "uninstantiated generic `export C fn` '" + f.m_Name +
                                                   "' cannot be exported; call or take a specialization or "
                                                   "remove `export C`",
                                               f.m_Span);
                    });
                if (outcome.bail != SemaBailKind::None)
                {
                    return outcome.bail;
                }
            }
        }
    }
    return SemaBailKind::None;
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
        if (units.HasHydrated() && program.m_NonRootBodyChecks)
        {
            *savedNonRoot = *program.m_NonRootBodyChecks;
            for (const auto& req : savedNonRoot->m_ConstForReqs)
            {
                reqsByFn[req.m_Fn].push_back(req);
            }
            for (const auto& edge : savedNonRoot->m_GenericEdges)
            {
                edgesByFn[edge.m_Caller].push_back(edge);
            }
        }
    }
    else if (program.m_NonRootBodyChecks)
    {
        savedNonRoot = program.m_NonRootBodyChecks;
        for (const auto& req : savedNonRoot->m_ConstForReqs)
        {
            reqsByFn[req.m_Fn].push_back(req);
        }
        for (const auto& edge : savedNonRoot->m_GenericEdges)
        {
            edgesByFn[edge.m_Caller].push_back(edge);
        }
        for (const auto& req : savedNonRoot->m_StaticAssertReqs)
        {
            assertsByFn[req.m_Fn].push_back(&req);
        }
    }
    const auto retainChecks = [&](const Unit* unit)
    { return !units.RootOnly() && savedNonRoot && (units.RetainEntryChecks() || unit != program.m_Units.front().get()); };
    for (const auto& entry : unitChecks)
    {
        const bool retain = retainChecks(entry.unit);
        for (const auto& req : entry.constForReqs)
        {
            reqsByFn[req.m_Fn].push_back(req);
            if (retain)
            {
                savedNonRoot->m_ConstForReqs.push_back(req);
            }
        }
        for (const auto& edge : entry.genericEdges)
        {
            edgesByFn[edge.m_Caller].push_back(edge);
            if (retain)
            {
                savedNonRoot->m_GenericEdges.push_back(edge);
            }
        }
        for (const auto& req : entry.staticAssertReqs)
        {
            if (retain)
            {
                savedNonRoot->m_StaticAssertReqs.push_back(req);
            }
            else
            {
                assertsByFn[req.m_Fn].push_back(&req);
            }
        }
    }
    if (!units.RootOnly() && savedNonRoot)
    {
        // Populate `assertsByFn` from `savedNonRoot->static_assert_reqs` ONLY after the
        // append loop completes so vector reallocation never invalidates pointers.
        for (const auto& req : savedNonRoot->m_StaticAssertReqs)
        {
            assertsByFn[req.m_Fn].push_back(&req);
        }
    }
    // Specialize any dual-kind (`Record` + `Enum`) default body per conformance unit into
    // single-kind helper templates so instantiation sees only matching `const for` arms and
    // private struct fields of `Self` remain visible to `T`'s own module.
    SpecializeDualKindDefaults(program, defaultConformanceUses, retainChecks, savedNonRoot, reqsByFn, edgesByFn,
                               assertsByFn, specStaticAsserts, pendingSpecStaticAsserts);
    if (!units.RootOnly() && savedNonRoot)
    {
        program.m_NonRootBodyChecks = savedNonRoot;
    }
    const auto check_bail = [](SemaBailKind bail)
    {
        if (bail != SemaBailKind::None)
        {
            SetThreadBail(bail);
            return true;
        }
        return false;
    };
    if (check_bail(CheckDefaultConformanceUses(program, defaultConformanceUses, unitChecks, reqsByFn, edgesByFn,
                                                assertsByFn)))
    {
        return;
    }
    if (!assertsByFn.empty())
    {
        const VerdictBypassContext assertBypassCtx(program);
        if (check_bail(CheckConcreteStaticAsserts(program, assertsByFn, edgesByFn, &assertBypassCtx,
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
    if (check_bail(CurrentThreadBail()))
    {
        return;
    }
    if (check_bail(CheckGenericCExports(program, units, unitChecks, edgesByFn)))
    {
        return;
    }
    if (!units.RootOnly() && savedNonRoot && !pendingSpecStaticAsserts.empty())
    {
        savedNonRoot->m_StaticAssertReqs.insert(savedNonRoot->m_StaticAssertReqs.end(),
                                                std::make_move_iterator(pendingSpecStaticAsserts.begin()),
                                                std::make_move_iterator(pendingSpecStaticAsserts.end()));
    }
}

auto CheckDirtyDeferredObligations(Program& program,
                                   std::span<const std::span<const ConcreteGenericCall>> concreteCallLists)
    -> SemaBailKind
{
    if (!program.m_NonRootBodyChecks)
    {
        return SemaBailKind::None;
    }
    const auto& savedNr = program.m_NonRootBodyChecks;
    ConstForRequirements reqsByFn;
    GenericCallEdges edgesByFn;
    StaticAssertMap assertsByFn;
    for (const auto& req : savedNr->m_ConstForReqs)
    {
        reqsByFn[req.m_Fn].push_back(req);
    }
    for (const auto& edge : savedNr->m_GenericEdges)
    {
        edgesByFn[edge.m_Caller].push_back(edge);
    }
    for (const auto& req : savedNr->m_StaticAssertReqs)
    {
        assertsByFn[req.m_Fn].push_back(&req);
    }
    if (const auto bail = CheckConcreteStaticAsserts(program, assertsByFn, edgesByFn, nullptr,
                                                     [&](const auto& checkCalls)
                                                     {
                                                         for (const auto& calls : concreteCallLists)
                                                         {
                                                             checkCalls(calls);
                                                         }
                                                     });
        bail != SemaBailKind::None)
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

} // namespace Agni
