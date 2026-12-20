#include "sema/conformance/Requirements.hpp"

#include <atomic>
#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <string>

#include "base/Cancellation.hpp"
#include "checked_module.h"
#include "diagnostics/Diagnostic.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/declarations.h"
#include "model/function.h"
#include "model/program.h"
#include "model/type.h"
#include "model/unit.h"
#include "sema/conformance/InterfaceResolution.hpp"
#include "sema/conformance/Targets.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
namespace Agni
{
namespace
{
using testing::Require;
void TestInterfaceArguments()
{
    auto program = testing::CheckModule("interface Pair<Rhs=Self> {} struct Item {x:u32;}");
    auto& unit = *program.units.front();
    const auto k_Target = ResolveConformanceTarget(program, unit, Type{"Item"}, {1, 2});
    size_t calls = 0;
    const auto k_Self = [&]
    {
        ++calls;
        return k_Target;
    };
    const auto k_Omitted = ResolveInterface(program, unit, Type{"Pair"}, {1, 2}, k_Self);
    Require(calls == 1 && k_Omitted.m_Owner == &unit && k_Omitted.m_Home == &unit.module &&
                k_Omitted.m_Interface == &unit.module.interfaces.front() &&
                k_Omitted.m_Arguments.at("Rhs") == k_Target && k_Omitted.m_InstanceArguments.at(0) == k_Target,
            "omitted interface parameter was not resolved as Self");
    Type written{"Pair"};
    auto arguments = std::make_shared<TypeArguments>(1);
    arguments->at(0).type = Type{"u32"};
    written.args = arguments;
    const auto k_Explicit = ResolveInterface(program, unit, written, {1, 2}, k_Self);
    Require(calls == 1 && k_Explicit.m_Arguments.at("Rhs") == Type{"u32"} && !k_Explicit.m_LocalArgument,
            "explicit interface argument evaluated the default");
    CheckConformanceSafety(*unit.source, true, *k_Explicit.m_Interface, {2, 3});
    Require(unit.source->diagnostics.size() == 1 && unit.source->diagnostics.front().code == "E0102",
            "unsafe marker lost its recoverable diagnostic");
    Require(IsStatementMethodTarget(program, Type{"u32"}) && !IsStatementMethodTarget(program, k_Target),
            "record and scalar methods followed the same lookup path");
}
void TestSafetyDiagnostics()
{
    Interface raw;
    raw.name = "Raw";
    raw.unsafe_interface = true;
    Interface safe;
    safe.name = "Safe";
    Source source{"item.agni", "item\nimpl Raw", {}};
    Source other{"other.agni", "impl unsafe Safe", {}};
    const auto k_Before = last_failure();
    CheckConformanceSafety(source, true, raw, {5, 13});
    CheckConformanceSafety(other, false, safe, {0, 16});
    Require(source.diagnostics.empty() && other.diagnostics.empty() && last_failure().count == k_Before.count &&
                last_failure().source == k_Before.source,
            "a matching marker recorded a failure");

    const auto k_Continued = RecoverNonThrowing(source,
                                                [&]
                                                {
                                                    CheckConformanceSafety(source, false, raw, {5, 13});
                                                });
    Require(k_Continued.ok && k_Continued.bail == SemaBailKind::kNone &&
                source.diagnostics.size() == 1 && last_failure().source == &source &&
                last_failure().count == k_Before.count + 1,
            "a recovered marker aborted registration");
    const auto& missing = source.diagnostics.front();
    Require(missing.code == "E0422" && missing.sequence == k_Before.count + 1 &&
                missing.message ==
                    "interface Raw is an unsafe interface; write `impl unsafe Raw` and keep its documented contract" &&
                missing.span.start == 5 && missing.span.end == 13 && missing.location &&
                missing.location->file == source.path && missing.location->bytes.start == 5 &&
                missing.location->bytes.end == 13 && missing.location->start == source.position(5) &&
                missing.location->end == source.position(13),
            "missing marker identity, location or message changed");

    CheckConformanceSafety(other, true, safe, {0, 16});
    Require(other.diagnostics.size() == 1 && last_failure().source == &other &&
                last_failure().count == k_Before.count + 2,
            "another source lost its report order");
    const auto& extra = other.diagnostics.front();
    Require(extra.code == "E0102" && extra.sequence == k_Before.count + 2 &&
                extra.message == "'unsafe' marks only a conformance to an unsafe interface or Share / Transfer; "
                                 "interface Safe is safe" &&
                extra.span.start == 0 && extra.span.end == 16 && extra.location && extra.location->file == other.path,
            "extra marker identity, location or message changed");

    const auto k_Recovered = RecoverNonThrowing(source,
                                                [&]
                                                {
                                                    return FailNonThrowing(source, "E0102", "later", {0, 4});
                                                });
    merge_diagnostics(source, 0, {{&other, 0}});
    Require(!k_Recovered.ok && k_Recovered.bail == SemaBailKind::kNone &&
                source.diagnostics.size() == 3 && source.diagnostics[0].code == "E0422" &&
                source.diagnostics[1].message == extra.message && source.diagnostics[2].message == "later" &&
                source.diagnostics[2].sequence == k_Before.count + 3 && last_failure().source == &source,
            "an ordinary failure no longer stopped or merged in report order");
}

void TestSafetyCutoff()
{
    Interface raw;
    raw.name = "Raw";
    raw.unsafe_interface = true;
    Source source{"item.agni", "impl Raw", {}};
    const auto k_Limit = error_limit();
    Require(k_Limit > 0, "cutoff test requires the default error limit");
    source.diagnostics.resize(k_Limit - 1);
    const auto k_Finished = RecoverNonThrowing(source,
                                               [&]
                                               {
                                                   CheckConformanceSafety(source, false, raw, {0, 8});
                                               });
    Require(k_Finished.ok && source.diagnostics.size() == k_Limit && source.diagnostics.back().code == "E0422",
            "a continued diagnostic triggered the fatal cutoff");
    const auto k_Stopped = RecoverNonThrowing(source,
                                              [&]
                                              {
                                                  RecordThreadStop(source, "E0102", "later", {1, 3});
                                              });
    ClearThreadBail();
    Require(k_Stopped.bail == SemaBailKind::kStop && source.diagnostics.size() == k_Limit + 2 &&
                source.diagnostics.back().code == "E0002" && source.diagnostics.back().span.start == 1 &&
                source.diagnostics.back().span.end == 3,
            "a subsequent stop did not apply the cutoff at the new failure");
    const std::atomic<bool> k_Cancel = true;
    const CancellationScope k_Scope(&k_Cancel);
    const auto k_Count = last_failure().count;
    const auto k_Cancelled = RecoverNonThrowing(source,
                                                [&]
                                                {
                                                    CheckConformanceSafety(source, false, raw, {0, 8});
                                                });
    ClearThreadBail();
    Require(k_Cancelled.bail == SemaBailKind::kCancelled && last_failure().count == k_Count &&
                source.diagnostics.size() == k_Limit + 2,
            "cancelled registration recorded a marker error");
}

void TestSafetyRegistration()
{
    const auto k_List = testing::CheckModule("unsafe interface Raw {} struct Item impl Raw {}", true);
    const auto k_Statement = testing::CheckModule("interface Safe {} u32 impl unsafe Safe;", true);
    Require(k_List.units.front()->source->diagnostics.front().code == "E0422" &&
                k_Statement.units.front()->source->diagnostics.front().code == "E0102" &&
                k_List.root_conformances.size() == 1 && k_Statement.root_conformances.size() == 1,
            "a marker diagnostic suppressed conformance registration");
}

void TestRequirementParts()
{
    auto program = testing::CheckModule("interface Read {type Item; fn read(self:&Self,n:u32):Self.Item;} struct "
                                        "Box {v:u32;} fn readBox(self:&Box,n:u32):u32{return self.v;}");
    auto& unit = *program.units.front();
    const auto& interface = unit.module.interfaces.front();
    const auto& requirement = interface.requirements.front();
    const auto& method = unit.module.functions.front();
    const auto& target = program.structures->at("test.Box")->type;
    RequirementMatcher matcher(program);
    for (const auto& parameter : requirement.parameters)
        matcher.Resolve(unit, interface, parameter.type, parameter.span);
    matcher.Resolve(unit, interface, requirement.result, requirement.span);
    const auto& concrete = requirement.parameters.at(1).type;
    Require(matcher.Parts().at({&interface, &concrete}) == Type{"u32"} &&
                !matcher.Parts().contains({&interface, &requirement.result}),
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
