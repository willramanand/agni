#include "sema/generics/ConcreteCalls.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/Digest.hpp"
#include "CheckedModule.hpp"
#include "model/BodyChecks.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/generics/ConstForTarget.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestTransitiveRequirement()
{
    auto program = Testing::CheckModule("struct Item {value:u32;} fn entry(){} fn inner(){}");
    auto& unit = *program.m_Units.front();
    auto& entry = unit.m_Module.m_Functions.at(0);
    const auto& inner = unit.m_Module.m_Functions.at(1);
    entry.m_LinkName = "probe";
    ProgramConstForReq obligation;
    obligation.m_Fn = &inner;
    obligation.m_SiteModule = "test";
    obligation.m_Target = program.m_Structures->at("test.Item")->m_Type;
    obligation.m_Bound.m_Name = "Field";
    obligation.m_Bound.m_CopyBound = true;
    size_t prefixes = 0;
    CheckConstForTarget(program, obligation, obligation.m_Target, *unit.m_Source, {1, 2},
                        [&]
                        {
                            ++prefixes;
                            return std::string("unused");
                        });
    Require(prefixes == 0, "built diagnostic context for a satisfied requirement");
    obligation.m_Bound.m_RecordBound = true;
    const ConstForRequirements k_Requirements{{&inner, {obligation}}};
    const GenericCallEdges k_Edges{{&entry, {{&entry, &inner, {}}}}, {&inner, {{&inner, &entry, {}}}}};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {2, 3}}};
    size_t passes = 0;
    const auto k_Visit = [&](const auto& pass)
    {
        ++passes;
        pass.Check(k_Calls);
    };
    CheckConcreteCalls(program, {}, {}, k_Visit);
    Require(passes == 0, "empty graph started a pass");
    auto& verdict = program.m_VerifiedInstanceVerdicts["probe()"];
    verdict.m_Passed = true;
    verdict.m_VerdictKey[0] = 1;
    verdict.m_TemplateDigest[0] = 1;
    verdict.m_LayoutDigest[0] = 1;
    verdict.m_ImplDigest[0] = 1;
    verdict.m_ConstDigest[0] = 1;
    const VerdictBypassContext k_Bypass(program);
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "unchecked source accepted an old verdict");
    CheckConcreteCalls(program, k_Requirements, k_Edges, k_Visit);
    const auto& diagnostics = unit.m_Source->m_Diagnostics;
    Require(passes == 1 && program.m_InstanceVerdictCheckerMisses == 1 && diagnostics.size() == 1 &&
                diagnostics.front().m_Code == "E0806" && diagnostics.front().m_Span.m_Start == 2 &&
                diagnostics.front().m_Message.find("instantiation chain: entry -> inner") != std::string::npos,
            "cyclic obligations failed to preserve the first path and diagnostic "
            "site");
    unit.m_SnapshotHydrated = true;
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges),
            "CR-191: hydrated snapshot without matching summary digests bypassed verdict check");
    CheckConcreteCalls(program, k_Requirements, k_Edges, k_Visit);
    Require(passes == 2 && program.m_InstanceVerdictCheckerHits == 0 && program.m_InstanceVerdictCheckerMisses == 2 &&
                diagnostics.size() == 2,
            "CR-191: hydrated snapshot without matching summary digests skipped obligation recheck");
    verdict.m_ConstDigest = {};
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "accepted an incomplete cached verdict");
}
void TestDeferredReference()
{
    auto program = Testing::CheckModule("fn entry(){} fn inner<T>(){}");
    auto& unit = *program.m_Units.front();
    const auto& entry = unit.m_Module.m_Functions.at(0);
    auto& inner = unit.m_Module.m_Functions.at(1);
    auto parameter = ScopedParameter(unit, {1, 2}, "T");
    parameter.m_Traits = std::make_shared<TypeTraits>();
    parameter.m_Traits->m_Borrows = true;
    inner.m_Result = Type::Compose(Type::Form::SharedReference, parameter);
    const auto k_Reference = Type::Compose(Type::Form::MutableReference, Type{"u32"});
    const GenericCallEdges k_Edges{{&entry, {{&entry, &inner, {k_Reference}}}}};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {4, 5}}};
    CheckConcreteCalls(program, {}, k_Edges,
                       [&](const auto& pass)
                       {
                           pass.Check(k_Calls);
                       });
    const auto& diagnostics = unit.m_Source->m_Diagnostics;
    Require(diagnostics.size() == 1 && diagnostics.front().m_Code == "E0902" && diagnostics.front().m_Span.m_Start == 4,
            "nested reference from an indirect instance missed the outer call site");
}
void TestAsyncByValueSelfBorrow()
{
    // CR-188: by-value Self in async requirements inherits borrow status from the
    // receiver/owner type parameter, never from an unrelated `ref type` assoc type.
    auto program = Testing::CheckModule("ref struct Wrap<ref T> { value: T; } interface Work { ref type Item; }");
    auto& unit = *program.m_Units.front();
    auto& work = unit.m_Module.m_Interfaces.at(0);

    Function consume;
    consume.m_Name = "consume";
    consume.m_AsyncFunction = true;
    consume.m_Parameters.emplace_back().m_Type = Type{"Self"};

    Function wrap;
    wrap.m_Name = "wrap";
    wrap.m_AsyncFunction = true;
    Type wrapArg{"Wrap"};
    std::vector<TypeArgument> wrapArgs;
    TypeArgument selfArg{};
    selfArg.m_Type = Type{"Self"};
    wrapArgs.push_back(std::move(selfArg));
    wrapArg.m_Args = std::make_shared<std::vector<TypeArgument>>(std::move(wrapArgs));
    wrap.m_Parameters.emplace_back().m_Type = std::move(wrapArg);

    Function pure;
    pure.m_Name = "pure";
    pure.m_AsyncFunction = true;
    pure.m_Parameters.emplace_back().m_Type = Type{"u32"};

    Function optSelf;
    optSelf.m_Name = "optSelf";
    optSelf.m_AsyncFunction = true;
    optSelf.m_Parameters.emplace_back().m_Type = Type::Compose(Type::Form::Optional, Type{"Self"});

    work.m_Requirements.reserve(4);
    work.m_Requirements.push_back(std::move(consume));
    work.m_Requirements.push_back(std::move(wrap));
    work.m_Requirements.push_back(std::move(pure));
    work.m_Requirements.push_back(std::move(optSelf));

    Require(!AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[0], false),
            "CR-188: non-borrowing receiver marked by-value Self async op borrowing");
    Require(AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[0], true),
            "CR-188: borrowing <ref T> receiver dropped borrow on by-value Self async op");
    // `ref struct Wrap<ref T>` preserves its template ref trait when parametric, so Wrap<Self>
    // borrows for both receiver states without triggering ThreadBail.
    Require(AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[1], false),
            "CR-188: parametric ref struct Wrap<Self> failed to report borrowing");
    Require(AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[1], true),
            "CR-188: borrowing <ref T> receiver dropped borrow on Wrap<Self> async op");
    Require(!AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[2], true),
            "CR-188: unrelated async op without Self was falsely marked borrowing");
    Require(!AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[3], false),
            "CR-188: non-borrowing receiver marked Self? async op borrowing");
    Require(AsyncRequirementBorrows(program, &unit, work, work.m_Requirements[3], true),
            "CR-188: borrowing <ref T> receiver dropped borrow on Self? async op");

    // Even when ownerParam.m_Ref is set (like InterfaceSignatures.cpp for ref type Item),
    // AppendAsyncOpProjections uses the explicit receiverBorrows flag.
    GenericParam ownedParam;
    ownedParam.m_Name = "Self";
    ownedParam.m_Ref = true;
    ownedParam.m_Type = ScopedParameter(unit, {0, 1}, "Self");
    AppendAsyncOpProjections(program, ownedParam, ownedParam.m_Type, &unit, work, {0, 1}, "Self.", false);
    Require(ownedParam.m_Projections.size() == 4 && !ownedParam.m_Projections[0].m_Ref &&
                !ownedParam.m_Projections[0].m_Type.BorrowParameter() && ownedParam.m_Projections[1].m_Ref &&
                !ownedParam.m_Projections[2].m_Ref && !ownedParam.m_Projections[3].m_Ref &&
                !ownedParam.m_Projections[3].m_Type.BorrowParameter(),
            "CR-188: unrelated ref type marked by-value Self async projections borrowing");

    GenericParam refParam;
    refParam.m_Name = "T";
    refParam.m_Ref = true;
    refParam.m_Type = ScopedParameter(unit, {0, 1}, "T");
    refParam.m_Type.m_Traits = std::make_shared<TypeTraits>();
    refParam.m_Type.m_Traits->m_Borrows = true;
    AppendAsyncOpProjections(program, refParam, refParam.m_Type, &unit, work, {0, 1}, "T.", true);
    Require(refParam.m_Projections.size() == 4 && refParam.m_Projections[0].m_Ref &&
                refParam.m_Projections[0].m_Type.BorrowParameter() && refParam.m_Projections[1].m_Ref &&
                refParam.m_Projections[1].m_Type.BorrowParameter() && !refParam.m_Projections[2].m_Ref &&
                !refParam.m_Projections[2].m_Type.BorrowParameter() && refParam.m_Projections[3].m_Ref &&
                refParam.m_Projections[3].m_Type.BorrowParameter(),
            "CR-188: borrowing <ref T> receiver failed to preserve borrow in async op projections");
}
void TestStaleVerdictAfterSummaryAdvance()
{
    // U-021: an intervening build that removes the only call and advances the unit
    // summary from P1 -> P2 must not let Build 3 reuse Build 1's `.iver` pass verdict.
    auto program = Testing::CheckModule("struct Item {value:u32;} fn entry(){} fn inner(){}");
    auto& unit = *program.m_Units.front();
    auto& entry = unit.m_Module.m_Functions.at(0);
    const auto& inner = unit.m_Module.m_Functions.at(1);
    entry.m_LinkName = "probe";

    Digest p1{};
    p1[0] = 0x11;
    Digest p2{};
    p2[0] = 0x22;

    UnitSummary summary;
    summary.m_Predict = p1;
    BodySummaries summaries;
    summaries.m_Predict = {p1};
    summaries.m_Used = {&summary};
    program.m_BodySummaries = &summaries;

    auto& verdict = program.m_VerifiedInstanceVerdicts["probe()"];
    verdict.m_Passed = true;
    verdict.m_VerdictKey[0] = 1;
    verdict.m_TemplateDigest[0] = 1;
    verdict.m_LayoutDigest[0] = 1;
    verdict.m_ImplDigest[0] = 1;
    verdict.m_ConstDigest[0] = 1;

    const GenericCallEdges k_Edges{{&entry, {{&entry, &inner, {}}}}};
    const VerdictBypassContext k_Bypass(program);
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges), "U-021: bypassed verdict with missing unit predictions");

    program.m_VerifiedInstanceUnitPredictions[VerdictUnitKey(unit)] = p1;
    Require(k_Bypass.CachedPass(entry, {}, k_Edges), "U-021: rejected valid verdict with matching prediction P1");

    // Simulate Build 2 advancing summary to P2 without replacing Build 1's `.iver`.
    summary.m_Predict = p2;
    summaries.m_Predict[0] = p2;
    Require(!k_Bypass.CachedPass(entry, {}, k_Edges),
            "U-021: reused stale Build 1 verdict after summary advanced P1 -> P2");

    ProgramConstForReq obligation;
    obligation.m_Fn = &inner;
    obligation.m_SiteModule = "test";
    obligation.m_Target = program.m_Structures->at("test.Item")->m_Type;
    obligation.m_Bound.m_Name = "Field";
    obligation.m_Bound.m_RecordBound = true;
    const ConstForRequirements k_Requirements{{&inner, {obligation}}};
    const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {2, 3}}};
    CheckConcreteCalls(program, k_Requirements, k_Edges,
                       [&](const auto& pass)
                       {
                           pass.Check(k_Calls);
                       });
    const auto& diagnostics = unit.m_Source->m_Diagnostics;
    Require(program.m_InstanceVerdictCheckerHits == 0 && program.m_InstanceVerdictCheckerMisses == 1 &&
                diagnostics.size() == 1 && diagnostics.front().m_Code == "E0806",
            "U-021: Build 3 failed to recheck and diagnose failing obligation after P1 -> P2 advance");
    program.m_BodySummaries = nullptr;
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestTransitiveRequirement();
    Agni::TestDeferredReference();
    Agni::TestAsyncByValueSelfBorrow();
    Agni::TestStaleVerdictAfterSummaryAdvance();
    return 0;
}
