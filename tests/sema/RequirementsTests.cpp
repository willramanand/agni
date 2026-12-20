#include "sema/conformance/Requirements.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "base/Cancellation.hpp"
#include "CheckedModule.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/conformance/Targets.hpp"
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
        return k_Target;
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
    const auto k_List = Testing::CheckModule("unsafe interface Raw {} struct Item impl Raw {}", true);
    const auto k_Statement = Testing::CheckModule("interface Safe {} u32 impl unsafe Safe;", true);
    Require(k_List.m_Units.front()->m_Source->m_Diagnostics.front().m_Code == "E0422" &&
                k_Statement.m_Units.front()->m_Source->m_Diagnostics.front().m_Code == "E0102" &&
                k_List.m_RootConformances.size() == 1 && k_Statement.m_RootConformances.size() == 1,
            "a marker diagnostic suppressed conformance registration");
}

void TestRequirementParts()
{
    auto program = Testing::CheckModule("interface Read {type Item; fn read(self:&Self,n:u32):Self.Item;} struct "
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
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestSafetyDiagnostics();
        Agni::TestInterfaceArguments();
        Agni::TestSafetyCutoff();
        Agni::TestSafetyRegistration();
        Agni::TestRequirementParts();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
