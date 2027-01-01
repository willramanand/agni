#include "sema/conformance/Requirements.hpp"

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/Cancellation.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/BodyChecks.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerOutcome.hpp"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/conformance/Targets.hpp"
#include "sema/generics/ConcreteCalls.hpp"
#include "sema/generics/Parameters.hpp"
#include "sema/generics/SelfTypes.hpp"
#include "sema/generics/VerdictBypass.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
namespace Agni
{
namespace
{
using Testing::Require;
void TestInterfaceArguments()
{
    auto program = Testing::CheckModule("interface Pair<Rhs=Self> {} struct Item {x:u32;}");
    auto& unit = *program.m_Units.front();
    const auto k_Target = ResolveConformanceTarget(program, unit, Type{"Item"}, {1, 2});
    size_t calls = 0;
    const auto k_Self = [&]
    {
        ++calls;
        return Type{k_Target};
    };
    const auto k_Omitted = ResolveInterface(program, unit, Type{"Pair"}, {1, 2}, k_Self);
    Require(calls == 1 && k_Omitted.m_Owner == &unit && k_Omitted.m_Home == &unit.m_Module &&
                k_Omitted.m_Interface == &unit.m_Module.m_Interfaces.front() &&
                k_Omitted.m_Arguments.at("Rhs") == k_Target && k_Omitted.m_InstanceArguments.at(0) == k_Target,
            "omitted interface parameter was not resolved as Self");
    Type written{"Pair"};
    const auto k_Arguments = std::make_shared<TypeArguments>(1);
    k_Arguments->at(0).m_Type = Type{"u32"};
    written.m_Args = k_Arguments;
    const auto k_Explicit = ResolveInterface(program, unit, written, {1, 2}, k_Self);
    Require(calls == 1 && k_Explicit.m_Arguments.at("Rhs") == Type{"u32"} && !k_Explicit.m_LocalArgument,
            "explicit interface argument evaluated the default");
    CheckConformanceSafety(*unit.m_Source, true, *k_Explicit.m_Interface, {2, 3});
    Require(unit.m_Source->m_Diagnostics.size() == 1 && unit.m_Source->m_Diagnostics.front().m_Code == "E0102",
            "unsafe marker lost its recoverable diagnostic");
    Require(IsStatementMethodTarget(program, Type{"u32"}) && !IsStatementMethodTarget(program, k_Target),
            "record and scalar methods followed the same lookup path");
}
void TestSafetyDiagnostics()
{
    Interface raw;
    raw.m_Name = "Raw";
    raw.m_UnsafeInterface = true;
    Interface safe;
    safe.m_Name = "Safe";
    Source source{"item.agni", "item\nimpl Raw", {}};
    Source other{"other.agni", "impl unsafe Safe", {}};
    const auto k_Before = LastFailure();
    CheckConformanceSafety(source, true, raw, {5, 13});
    CheckConformanceSafety(other, false, safe, {0, 16});
    Require(source.m_Diagnostics.empty() && other.m_Diagnostics.empty() && LastFailure().m_Count == k_Before.m_Count &&
                LastFailure().m_Source == k_Before.m_Source,
            "a matching marker recorded a failure");

    const auto k_Continued = RecoverNonThrowing(source,
                                                [&]
                                                {
                                                    CheckConformanceSafety(source, false, raw, {5, 13});
                                                });
    Require(k_Continued.m_Ok && k_Continued.m_Bail == SemaBailKind::None && source.m_Diagnostics.size() == 1 &&
                LastFailure().m_Source == &source && LastFailure().m_Count == k_Before.m_Count + 1,
            "a recovered marker aborted registration");
    const auto& missing = source.m_Diagnostics.front();
    Require(missing.m_Code == "E0422" && missing.m_Sequence == k_Before.m_Count + 1 &&
                missing.m_Message ==
                    "interface Raw is an unsafe interface; write `impl unsafe Raw` and keep its documented contract" &&
                missing.m_Span.m_Start == 5 && missing.m_Span.m_End == 13 && missing.m_Location &&
                missing.m_Location->m_File == source.m_Path && missing.m_Location->m_Bytes.m_Start == 5 &&
                missing.m_Location->m_Bytes.m_End == 13 && missing.m_Location->m_Start == source.Position(5) &&
                missing.m_Location->m_End == source.Position(13),
            "missing marker identity, location or message changed");

    CheckConformanceSafety(other, true, safe, {0, 16});
    Require(other.m_Diagnostics.size() == 1 && LastFailure().m_Source == &other &&
                LastFailure().m_Count == k_Before.m_Count + 2,
            "another source lost its report order");
    const auto& extra = other.m_Diagnostics.front();
    Require(extra.m_Code == "E0102" && extra.m_Sequence == k_Before.m_Count + 2 &&
                extra.m_Message == "'unsafe' marks only a conformance to an unsafe interface or Share / Transfer; "
                                   "interface Safe is safe" &&
                extra.m_Span.m_Start == 0 && extra.m_Span.m_End == 16 && extra.m_Location &&
                extra.m_Location->m_File == other.m_Path,
            "extra marker identity, location or message changed");

    const auto k_Recovered = RecoverNonThrowing(source,
                                                [&]
                                                {
                                                    return FailNonThrowing(source, "E0102", "later", {0, 4});
                                                });
    MergeDiagnostics(source, 0, {{&other, 0}});
    Require(!k_Recovered.m_Ok && k_Recovered.m_Bail == SemaBailKind::None && source.m_Diagnostics.size() == 3 &&
                source.m_Diagnostics[0].m_Code == "E0422" && source.m_Diagnostics[1].m_Message == extra.m_Message &&
                source.m_Diagnostics[2].m_Message == "later" &&
                source.m_Diagnostics[2].m_Sequence == k_Before.m_Count + 3 && LastFailure().m_Source == &source,
            "an ordinary failure no longer stopped or merged in report order");
}

void TestSafetyCutoff()
{
    Interface raw;
    raw.m_Name = "Raw";
    raw.m_UnsafeInterface = true;
    Source source{"item.agni", "impl Raw", {}};
    const auto k_Limit = ErrorLimit();
    Require(k_Limit > 0, "cutoff test requires the default error limit");
    source.m_Diagnostics.resize(k_Limit - 1);
    const auto k_Finished = RecoverNonThrowing(source,
                                               [&]
                                               {
                                                   CheckConformanceSafety(source, false, raw, {0, 8});
                                               });
    Require(k_Finished.m_Ok && source.m_Diagnostics.size() == k_Limit && source.m_Diagnostics.back().m_Code == "E0422",
            "a continued diagnostic triggered the fatal cutoff");
    const auto k_Stopped = RecoverNonThrowing(source,
                                              [&]
                                              {
                                                  RecordThreadStop(source, "E0102", "later", {1, 3});
                                              });
    ClearThreadBail();
    Require(k_Stopped.m_Bail == SemaBailKind::Stop && source.m_Diagnostics.size() == k_Limit + 2 &&
                source.m_Diagnostics.back().m_Code == "E0002" && source.m_Diagnostics.back().m_Span.m_Start == 1 &&
                source.m_Diagnostics.back().m_Span.m_End == 3,
            "a subsequent stop did not apply the cutoff at the new failure");
    const std::atomic<bool> k_Cancel = true;
    const CancellationScope k_Scope(&k_Cancel);
    const auto k_Count = LastFailure().m_Count;
    const auto k_Cancelled = RecoverNonThrowing(source,
                                                [&]
                                                {
                                                    CheckConformanceSafety(source, false, raw, {0, 8});
                                                });
    ClearThreadBail();
    Require(k_Cancelled.m_Bail == SemaBailKind::Cancelled && LastFailure().m_Count == k_Count &&
                source.m_Diagnostics.size() == k_Limit + 2,
            "cancelled registration recorded a marker error");
}

void TestSafetyRegistration()
{
    const auto k_List = Testing::CheckModule("unsafe interface Raw {} struct Item: Raw {}", true);
    const auto k_Statement = Testing::CheckModule("interface Safe {} u32 impl unsafe Safe;", true);
    Require(k_List.m_Units.front()->m_Source->m_Diagnostics.front().m_Code == "E0422" &&
                k_Statement.m_Units.front()->m_Source->m_Diagnostics.front().m_Code == "E0102" &&
                k_List.m_RootConformances.size() == 1 && k_Statement.m_RootConformances.size() == 1,
            "a marker diagnostic suppressed conformance registration");
}

void TestRequirementParts()
{
    auto program = Testing::CheckModule("interface Read {type Item; fn read(n:u32):Self::Item;} struct "
                                        "Box {v:u32;} fn readBox(self:&Box,n:u32):u32{return self.v;}");
    auto& unit = *program.m_Units.front();
    const auto& interface = unit.m_Module.m_Interfaces.front();
    const auto& requirement = interface.m_Requirements.front();
    const auto& method = unit.m_Module.m_Functions.front();
    const auto& target = program.m_Structures->at("test.Box")->m_Type;
    RequirementMatcher matcher(program);
    for (const auto& parameter : requirement.m_Parameters)
    {
        matcher.Resolve(unit, interface, parameter.m_Type, parameter.m_Span);
    }
    matcher.Resolve(unit, interface, requirement.m_Result, requirement.m_Span);
    const auto& concrete = requirement.m_Parameters.at(1).m_Type;
    Require(matcher.Parts().at({&interface, &concrete}) == Type{"u32"} &&
                !matcher.Parts().contains({&interface, &requirement.m_Result}),
            "resolver cached unresolved Self parts");
    RequirementBindings bindings{&unit, &target, {{"Item", Type{"u32"}}}, &interface, {}};
    Require(matcher.Matches(requirement, method, bindings), "substituted method was rejected");
    bindings.m_Types.at("Item") = Type{"bool"};
    Require(!matcher.Matches(requirement, method, bindings), "stale projection reused across matches");
}

void TestGenericRequirementAndTuples()
{
    // CR-161: interface parameter inside named generic type Box<T>.
    auto boxed = Testing::CheckModule(R"(
struct Box<V> { v: V; }
interface Wrap<T> { fn put(b: Box<T>); }
struct S {}
fn putOk(self: &S, b: Box<u32>) {}
fn putBad(self: &S, b: Box<i64>) {}
)");
    auto& bUnit = *boxed.m_Units.front();
    const auto& wrapIface = bUnit.m_Module.m_Interfaces.front();
    const auto& wrapReq = wrapIface.m_Requirements.front();
    const auto& sTarget = boxed.m_Structures->at("test.S")->m_Type;
    RequirementMatcher bMatcher(boxed);
    for (const auto& p : wrapReq.m_Parameters)
    {
        bMatcher.Resolve(bUnit, wrapIface, p.m_Type, p.m_Span);
    }
    bMatcher.Resolve(bUnit, wrapIface, wrapReq.m_Result, wrapReq.m_Span);
    const RequirementBindings k_WrapBindings{&bUnit, &sTarget, {}, &wrapIface, {{"T", Type{"u32"}}}};
    Require(bMatcher.Matches(wrapReq, bUnit.m_Module.m_Functions[0], k_WrapBindings),
            "interface parameter inside Box<T> did not match concrete argument");
    Require(!bMatcher.Matches(wrapReq, bUnit.m_Module.m_Functions[1], k_WrapBindings),
            "interface parameter inside Box<T> accepted wrong concrete argument");

    // CR-163 & CR-164: inherited associated type bare vs inside generic return, and tuple with Self.Output.
    auto inherited = Testing::CheckModule(R"(
struct Poll<V> { v: V; }
interface Base { type Output; }
interface Sub: Base {
    fn bare(): Self::Output;
    fn wrapped(): Poll<Self::Output>;
    fn paired(): Poll<(Self::Output, u32)>;
}
struct Impl {}
fn bareOk(self: &Impl): i32 { return 0; }
fn bareBad(self: &Impl): bool { return false; }
fn wrappedOk(self: &Impl): Poll<i32> { return Poll<i32> { v: 0 }; }
fn wrappedBad(self: &Impl): Poll<bool> { return Poll<bool> { v: false }; }
fn pairedOk(self: &Impl): Poll<(i32, u32)> { return Poll<(i32, u32)> { v: (0, 1) }; }
fn pairedBad(self: &Impl): Poll<(bool, u32)> { return Poll<(bool, u32)> { v: (false, 1) }; }
)");
    auto& iUnit = *inherited.m_Units.front();
    const auto& baseIface = iUnit.m_Module.m_Interfaces[0];
    const auto& subIface = iUnit.m_Module.m_Interfaces[1];
    const auto& implTarget = inherited.m_Structures->at("test.Impl")->m_Type;
    inherited.m_AssociatedTypes[{&baseIface, "test.Impl"}]["Output"] = Type{"i32"};
    RequirementMatcher iMatcher(inherited);
    for (const auto& req : subIface.m_Requirements)
    {
        for (const auto& p : req.m_Parameters)
        {
            iMatcher.Resolve(iUnit, subIface, p.m_Type, p.m_Span);
        }
        iMatcher.Resolve(iUnit, subIface, req.m_Result, req.m_Span);
    }
    const RequirementBindings k_SubBindings{&iUnit, &implTarget, {}, &subIface, {}};
    Require(iMatcher.Matches(subIface.m_Requirements[0], iUnit.m_Module.m_Functions[0], k_SubBindings) &&
                !iMatcher.Matches(subIface.m_Requirements[0], iUnit.m_Module.m_Functions[1], k_SubBindings),
            "bare inherited associated type mismatch");
    Require(iMatcher.Matches(subIface.m_Requirements[1], iUnit.m_Module.m_Functions[2], k_SubBindings) &&
                !iMatcher.Matches(subIface.m_Requirements[1], iUnit.m_Module.m_Functions[3], k_SubBindings),
            "inherited associated type inside Poll<Self.Output> failed");
    Require(iMatcher.Matches(subIface.m_Requirements[2], iUnit.m_Module.m_Functions[4], k_SubBindings) &&
                !iMatcher.Matches(subIface.m_Requirements[2], iUnit.m_Module.m_Functions[5], k_SubBindings),
            "tuple containing Self.Output inside Poll<(Self.Output, u32)> failed");
}

void TestDependentInterfaceDefaultRejected()
{
    // U-017 / U-019 negative control: dependent interface defaults (I<A, B = A>) are rejected
    // at conformance resolution with E0102 because InterfaceResolution.cpp only special-cases Self.
    auto program = Testing::CheckModule(R"(
interface Dep<A, B = A> {}
struct S: Dep<u32> {}
)",
                                        true);
    const auto& diags = program.m_Units.front()->m_Source->m_Diagnostics;
    Require(!diags.empty() && diags.front().m_Code == "E0100", "dependent interface default did not fail with E0100");
}

void TestConcreteCallsScopedAndSynthesized()
{
    // CR-179: ConstForChecks visited set must distinguish same-display types in distinct modules.
    {
        auto program = Testing::CheckModule("struct Item { v: u32; } fn entry(){} fn inner<T>(){}");
        auto& unit = *program.m_Units.front();
        const auto& entry = unit.m_Module.m_Functions.at(0);
        auto& inner = unit.m_Module.m_Functions.at(1);
        const Type k_ParamT = ScopedParameter(unit, {1, 2}, "T");
        inner.m_Generics.front().m_Type = k_ParamT;

        const Type k_ModA{"mod_a.Item"};
        const Type k_ModB{"mod_b.Item"};
        Structure itemA;
        itemA.m_Name = "Item";
        itemA.m_ModuleName = "mod_a";
        itemA.m_Type = k_ModA;
        Field fieldA;
        fieldA.m_Name = "v";
        fieldA.m_PublicSymbol = true;
        fieldA.m_Type = Type{"u32"};
        itemA.m_Fields.push_back(fieldA);
        Structure itemB;
        itemB.m_Name = "Item";
        itemB.m_ModuleName = "mod_b";
        itemB.m_Type = k_ModB;
        Field fieldB;
        fieldB.m_Name = "v";
        fieldB.m_PublicSymbol = true;
        fieldB.m_Type = Type::Compose(Type::Form::MutableReference, Type{"u32"});
        itemB.m_Fields.push_back(fieldB);
        program.m_Structures->emplace("mod_a.Item", &itemA);
        program.m_Structures->emplace("mod_b.Item", &itemB);

        ProgramConstForReq req;
        req.m_Fn = &inner;
        req.m_SiteModule = "test";
        req.m_Target = k_ParamT;
        req.m_Bound.m_Name = "Copy";
        req.m_Bound.m_CopyBound = true;
        const ConstForRequirements k_Reqs{{&inner, {req}}};
        // mod_a.Item passes, mod_b.Item fails, repeated mod_b.Item must deduplicate.
        const GenericCallEdges k_Edges{
            {&entry, {{&entry, &inner, {k_ModA}}, {&entry, &inner, {k_ModB}}, {&entry, &inner, {k_ModB}}}}};
        const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {2, 3}}};
        CheckConcreteCalls(program, k_Reqs, k_Edges,
                           [&](const auto& pass)
                           {
                               pass.Check(k_Calls);
                           });
        ClearThreadBail();
        const auto& diags = unit.m_Source->m_Diagnostics;
        Require(diags.size() == 1 && diags.front().m_Code == "E0806",
                "CR-179: ConstForChecks failed to distinguish mod_a.Item vs mod_b.Item or deduplicate repeats");
    }

    // CR-179: DeferredReferenceChecks visited set must distinguish same-display types in distinct modules.
    {
        auto program = Testing::CheckModule("fn entry(){} fn inner<T>(){}");
        auto& unit = *program.m_Units.front();
        const auto& entry = unit.m_Module.m_Functions.at(0);
        auto& inner = unit.m_Module.m_Functions.at(1);
        Type paramT = ScopedParameter(unit, {1, 2}, "T");
        paramT.m_Traits = std::make_shared<TypeTraits>();
        paramT.m_Traits->m_Borrows = true;
        inner.m_Generics.front().m_Type = paramT;
        inner.m_Result = Type::Compose(Type::Form::SharedReference, paramT);

        Type modA{"mod_a.Item"};
        modA.m_Traits = std::make_shared<TypeTraits>();
        modA.m_Traits->m_Borrows = true;
        Type modB{"mod_b.Item"};
        modB.m_Traits = std::make_shared<TypeTraits>();
        modB.m_Traits->m_Borrows = true;
        modB.m_Traits->m_MutableBorrows = true;

        const GenericCallEdges k_Edges{
            {&entry, {{&entry, &inner, {modA}}, {&entry, &inner, {modB}}, {&entry, &inner, {modB}}}}};
        const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {4, 5}}};
        CheckConcreteCalls(program, {}, k_Edges,
                           [&](const auto& pass)
                           {
                               pass.Check(k_Calls);
                           });
        ClearThreadBail();
        const auto& diags = unit.m_Source->m_Diagnostics;
        Require(diags.size() == 1 && diags.front().m_Message.find("mutable") != std::string::npos,
                "CR-179: DeferredReferenceChecks failed to distinguish mod_a.Item vs mod_b.Item or deduplicate "
                "repeats");
    }

    // CR-180: DeferredReferenceChecks must include reachable synthesized methods.
    {
        auto program = Testing::CheckModule("fn entry(){}");
        auto& unit = *program.m_Units.front();
        const auto& entry = unit.m_Module.m_Functions.at(0);
        auto synth = std::make_unique<Function>();
        synth->m_Name = "$default$I.get";
        GenericParam gp;
        gp.m_Name = "T";
        gp.m_Type = ScopedParameter(unit, {1, 2}, "T");
        gp.m_Type.m_Traits = std::make_shared<TypeTraits>();
        gp.m_Type.m_Traits->m_Borrows = true;
        synth->m_Result = Type::Compose(Type::Form::SharedReference, gp.m_Type);
        synth->m_Generics.push_back(std::move(gp));
        const Function* synthPtr = synth.get();
        unit.m_Module.m_SynthesizedMethods.push_back(std::move(synth));

        const Type k_MutRef = Type::Compose(Type::Form::MutableReference, Type{"u32"});
        const GenericCallEdges k_Edges{{&entry, {{&entry, synthPtr, {k_MutRef}}}}};
        const std::vector<ConcreteGenericCall> k_Calls{{&entry, {}, &unit, {6, 7}}};
        CheckConcreteCalls(program, {}, k_Edges,
                           [&](const auto& pass)
                           {
                               pass.Check(k_Calls);
                           });
        ClearThreadBail();
        const auto& diags = unit.m_Source->m_Diagnostics;
        Require(diags.size() == 1 && diags.front().m_Code == "E0902",
                "CR-180: synthesized deferred-ref method missed result diagnostic");
    }
}

void TestConcreteCallsExpansionBound()
{
    // CR-181: growing recursive instantiation must stop deterministically with E0002.
    {
        auto program = Testing::CheckModule("fn grow<T>(){}");
        auto& unit = *program.m_Units.front();
        auto& grow = unit.m_Module.m_Functions.at(0);
        const Type k_ParamT = ScopedParameter(unit, {1, 2}, "T");
        grow.m_Generics.front().m_Type = k_ParamT;

        ProgramConstForReq req;
        req.m_Fn = &grow;
        req.m_SiteModule = "test";
        req.m_Target = k_ParamT;
        req.m_Bound.m_Name = "Copy";
        req.m_Bound.m_CopyBound = true;
        const ConstForRequirements k_Reqs{{&grow, {req}}};
        const Type k_OptT = Type::Compose(Type::Form::Optional, k_ParamT);
        const GenericCallEdges k_Edges{{&grow, {{&grow, &grow, {k_OptT}}}}};
        const std::vector<ConcreteGenericCall> k_Calls{{&grow, {Type{"u32"}}, &unit, {2, 3}}};
        CheckConcreteCalls(program, k_Reqs, k_Edges,
                           [&](const auto& pass)
                           {
                               pass.Check(k_Calls);
                           });
        ClearThreadBail();
        const auto& diags = unit.m_Source->m_Diagnostics;
        Require(!diags.empty() && diags.back().m_Code == "E0002",
                "CR-181: growing recursive instantiation did not terminate with E0002");
    }

    // CR-181: repeated identical recursive calls deduplicate and stay clean.
    {
        auto program = Testing::CheckModule("fn loop<T>(){}");
        auto& unit = *program.m_Units.front();
        auto& loop = unit.m_Module.m_Functions.at(0);
        const Type k_ParamT = ScopedParameter(unit, {1, 2}, "T");
        loop.m_Generics.front().m_Type = k_ParamT;
        ProgramConstForReq req;
        req.m_Fn = &loop;
        req.m_SiteModule = "test";
        req.m_Target = k_ParamT;
        req.m_Bound.m_Name = "Copy";
        req.m_Bound.m_CopyBound = true;
        const ConstForRequirements k_Reqs{{&loop, {req}}};
        const GenericCallEdges k_Edges{{&loop, {{&loop, &loop, {k_ParamT}}, {&loop, &loop, {k_ParamT}}}}};
        const std::vector<ConcreteGenericCall> k_Calls{{&loop, {Type{"u32"}}, &unit, {2, 3}}};
        CheckConcreteCalls(program, k_Reqs, k_Edges,
                           [&](const auto& pass)
                           {
                               pass.Check(k_Calls);
                           });
        ClearThreadBail();
        Require(unit.m_Source->m_Diagnostics.empty(), "CR-181: repeated identical calls triggered expansion failure");
    }
}

void TestSelfTypesAndAsyncBorrows()
{
    // CR-183 & CR-184: .Op borrows must resolve the target requirement, guard cycles, and set q.m_Ref.
    {
        auto program = Testing::CheckModule("");
        auto& unit = *program.m_Units.front();
        Interface iface;
        iface.m_Name = "Ops";

        Function plainReq;
        plainReq.m_Name = "plain";
        plainReq.m_AsyncFunction = true;
        plainReq.m_Parameters.emplace_back().m_Type = Type{"u32"};

        Function lentReq;
        lentReq.m_Name = "lent";
        lentReq.m_AsyncFunction = true;
        lentReq.m_Parameters.emplace_back().m_Type = Type::Compose(Type::Form::SharedReference, Type{"u32"});

        Function usePlain;
        usePlain.m_Name = "usePlain";
        usePlain.m_AsyncFunction = true;
        usePlain.m_Parameters.emplace_back().m_Type = Type{"Self.plain.Op"};

        Function useLent;
        useLent.m_Name = "useLent";
        useLent.m_AsyncFunction = true;
        useLent.m_Parameters.emplace_back().m_Type = Type{"Self.lent.Op"};

        Function cycA;
        cycA.m_Name = "cycA";
        cycA.m_AsyncFunction = true;
        cycA.m_Parameters.emplace_back().m_Type = Type{"Self.cycB.Op"};

        Function cycB;
        cycB.m_Name = "cycB";
        cycB.m_AsyncFunction = true;
        cycB.m_Parameters.emplace_back().m_Type = Type{"Self.cycA.Op"};

        iface.m_Requirements.reserve(6);
        iface.m_Requirements.push_back(std::move(plainReq));
        iface.m_Requirements.push_back(std::move(lentReq));
        iface.m_Requirements.push_back(std::move(usePlain));
        iface.m_Requirements.push_back(std::move(useLent));
        iface.m_Requirements.push_back(std::move(cycA));
        iface.m_Requirements.push_back(std::move(cycB));
        Require(!AsyncRequirementBorrows(program, &unit, iface, iface.m_Requirements[2]),
                "CR-183: non-borrowing .Op requirement was marked borrowing");
        Require(AsyncRequirementBorrows(program, &unit, iface, iface.m_Requirements[3]),
                "CR-183: borrowing .Op requirement was not marked borrowing");
        Require(!AsyncRequirementBorrows(program, &unit, iface, iface.m_Requirements[4]),
                "CR-183: mutually recursive .Op requirements did not converge cleanly");

        GenericParam ownerParam;
        ownerParam.m_Name = "T";
        ownerParam.m_Type = ScopedParameter(unit, {0, 1}, "T");
        AppendAsyncOpProjections(program, ownerParam, ownerParam.m_Type, &unit, iface, {0, 1}, "T.");
        Require(ownerParam.m_Projections.size() == 6 && !ownerParam.m_Projections[0].m_Ref &&
                    !ownerParam.m_Projections[0].m_Type.BorrowParameter() && ownerParam.m_Projections[1].m_Ref &&
                    ownerParam.m_Projections[1].m_Type.BorrowParameter() && !ownerParam.m_Projections[2].m_Ref &&
                    ownerParam.m_Projections[3].m_Ref,
                "CR-184: projection m_Ref and BorrowParameter disagreed");
    }

    // CR-186: inherited ref associated type must propagate borrowing.
    {
        auto program = Testing::CheckModule("interface Base { ref type Item; } interface Child: Base {}");
        auto& unit = *program.m_Units.front();
        const auto& child = unit.m_Module.m_Interfaces.at(1);
        Function req;
        req.m_Name = "take";
        req.m_AsyncFunction = true;
        req.m_Parameters.emplace_back().m_Type = Type{"Self.Item"};
        Require(AsyncRequirementBorrows(program, &unit, child, req),
                "CR-186: inherited ref associated type was ignored for async borrow inference");
    }

    // CR-187: SpellsSelf must inspect function-pointer parameters, without marking fn pointers borrowing.
    {
        const Type k_SelfFn = Type::FunctionPointer({Type{"Self.Item"}}, Type{"u32"});
        const Type k_PlainFn = Type::FunctionPointer({Type{"u32"}}, Type{"bool"});
        Require(SpellsSelf(k_SelfFn) && !SpellsSelf(k_PlainFn),
                "CR-187: SpellsSelf failed to inspect function-pointer parameters");

        auto program = Testing::CheckModule("interface Base { ref type Item; }");
        auto& unit = *program.m_Units.front();
        const auto& base = unit.m_Module.m_Interfaces.at(0);
        Function fnPtrReq;
        fnPtrReq.m_Name = "cb";
        fnPtrReq.m_AsyncFunction = true;
        fnPtrReq.m_Parameters.emplace_back().m_Type =
            Type::FunctionPointer({Type{"Self.Item"}}, Type::Compose(Type::Form::SharedReference, Type{"u32"}));
        Require(!AsyncRequirementBorrows(program, &unit, base, fnPtrReq),
                "CR-187: function pointer returning reference was falsely treated as borrowing");
    }

    // CR-189: method-local generics in async requirements must resolve and shadow outer same-spelling generics.
    {
        auto program = Testing::CheckModule("");
        auto& unit = *program.m_Units.front();
        Interface outerRef;
        outerRef.m_Name = "OuterRef";
        GenericParam outerRefT;
        outerRefT.m_Name = "T";
        outerRefT.m_Ref = true;
        outerRef.m_Generics.push_back(outerRefT);
        Function shadowPlain;
        shadowPlain.m_Name = "shadowPlain";
        shadowPlain.m_AsyncFunction = true;
        GenericParam localPlainT;
        localPlainT.m_Name = "T";
        localPlainT.m_Ref = false;
        shadowPlain.m_Generics.push_back(localPlainT);
        shadowPlain.m_Parameters.emplace_back().m_Type = Type{"T"};
        Require(!AsyncRequirementBorrows(program, &unit, outerRef, shadowPlain),
                "CR-189: local non-ref generic failed to shadow outer ref generic");

        Interface outerPlain;
        outerPlain.m_Name = "OuterPlain";
        GenericParam outerPlainT;
        outerPlainT.m_Name = "T";
        outerPlainT.m_Ref = false;
        outerPlain.m_Generics.push_back(outerPlainT);
        Function shadowRef;
        shadowRef.m_Name = "shadowRef";
        shadowRef.m_AsyncFunction = true;
        GenericParam localRefT;
        localRefT.m_Name = "T";
        localRefT.m_Ref = true;
        shadowRef.m_Generics.push_back(localRefT);
        shadowRef.m_Parameters.emplace_back().m_Type = Type{"T"};
        Require(AsyncRequirementBorrows(program, &unit, outerPlain, shadowRef),
                "CR-189: local ref generic failed to shadow outer non-ref generic");
    }
}

void TestVerdictBypassRejectsHydrated()
{
    // CR-191: snapshot hydration alone must not prove an old verdict is current.
    auto program = Testing::CheckModule("fn entry(){}");
    auto& unit = *program.m_Units.front();
    auto& entry = unit.m_Module.m_Functions.at(0);
    entry.m_LinkName = "probe";
    auto& verdict = program.m_VerifiedInstanceVerdicts["probe()"];
    verdict.m_Passed = true;
    verdict.m_VerdictKey[0] = 1;
    verdict.m_TemplateDigest[0] = 1;
    verdict.m_LayoutDigest[0] = 1;
    verdict.m_ImplDigest[0] = 1;
    verdict.m_ConstDigest[0] = 1;
    unit.m_SnapshotHydrated = true;
    const VerdictBypassContext k_Bypass(program);
    Require(!k_Bypass.CachedPass(entry, {}, {}), "CR-191: snapshot hydration alone bypassed instance verdict check");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    Agni::TestSafetyDiagnostics();
    Agni::TestInterfaceArguments();
    Agni::TestSafetyCutoff();
    Agni::TestSafetyRegistration();
    Agni::TestRequirementParts();
    Agni::TestGenericRequirementAndTuples();
    Agni::TestDependentInterfaceDefaultRejected();
    Agni::TestConcreteCallsScopedAndSynthesized();
    Agni::TestConcreteCallsExpansionBound();
    Agni::TestSelfTypesAndAsyncBorrows();
    Agni::TestVerdictBypassRejectsHydrated();
    return 0;
}
