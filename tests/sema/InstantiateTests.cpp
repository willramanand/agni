#include <cstddef>
#include <exception>
#include <iostream>
#include <memory>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Declarations.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "model/Traits.hpp"
#include "model/Type.hpp"
#include "model/Unit.hpp"
#include "sema/body/WorkerContext.hpp"
#include "sema/generics/InstanceBounds.hpp"
#include "sema/generics/SettleInstances.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "sema/types/Construction.hpp"
#include "sema/types/VoidResult.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
using Testing::Require;
void TestConstruction()
{
    auto program = Testing::CheckModule("struct Box<T: Copy>{field:T;} enum Maybe<T: Copy>{some{field:T},none}");
    auto& unit = *program.m_Units.at(0);
    const auto& box = unit.m_Module.m_Structures.at(0);
    const auto& maybe = unit.m_Module.m_Enumerations.at(0);
    const Type k_Arg{"u32"};
    const Type k_Record = InstantiateType(program, &box, nullptr, {k_Arg}, &unit, {});
    const Type k_Variant = InstantiateType(program, nullptr, &maybe, {k_Arg}, &unit, {});
    const size_t k_Bytes = program.m_InstanceNameBytes;
    Require(InstantiateType(program, &box, nullptr, {k_Arg}, &unit, {}) == k_Record &&
                InstantiateType(program, nullptr, &maybe, {k_Arg}, &unit, {}) == k_Variant &&
                program.m_InstanceNameBytes == k_Bytes,
            "repeated instantiation changed identity");
    auto* structure = program.m_Structures->at(k_Record.m_Name.Str());
    auto* enumeration = program.m_Enumerations->at(k_Variant.m_Name.Str());
    Require(structure->m_Fields.at(0).m_Type == k_Arg && enumeration->m_Variants.at(0).m_Fields.at(0).m_Type == k_Arg &&
                StructureHasNoPadding(program, *structure),
            "failed to settle substituted fields");
    Require(!program.m_TypeParameters && !program.m_InstanceNesting && program.m_UnsettledInstances.empty(),
            "unfinished instance escaped");
    BodyCheckContext context;
    context.m_Speculative = true;
    ClearThreadBail();
    {
        const ScopedWorkerContext k_Worker(context);
        (void)InstantiateType(program, &box, nullptr, {Type{"u64"}}, &unit, {});
    }
    const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
    ClearThreadBail();
    Require(k_Deferred && context.m_MissRequest && context.m_MissRequest->m_Args.at(0).m_Name == "u64" &&
                program.m_InstanceNameBytes == k_Bytes,
            "worker did not defer new instance");
    program.m_UnsettledInstances = {k_Record.m_Name.Str(), k_Variant.m_Name.Str()};
    DiscardPendingInstances(program);
    Require(structure->m_Poisoned && enumeration->m_Poisoned && program.m_UnsettledInstances.empty(),
            "discard did not poison entire group");
    ClearThreadBail();
    InstantiateType(program, &box, nullptr, {k_Arg}, &unit, {});
    const bool k_Poisoned = CurrentThreadBail() == ThreadBailKind::Poisoned;
    ClearThreadBail();
    Require(k_Poisoned, "reused poisoned instance");
}
void TestDeferredBounds()
{
    Program program;
    const auto k_Unit = Testing::ParseModule("", "test", false);
    std::vector<GenericParam> generics(2);
    generics[1].m_Name = "T";
    generics[1].m_CopyBound = true;
    Type value{"test.Later"};
    value.m_Traits = std::make_shared<TypeTraits>();
    CheckInstanceBounds(program, generics, {Type{"u32"}, value}, "Holder", *k_Unit, {2, 3});
    Require(program.m_DeferredBounds.size() == 1 && program.m_DeferredBounds[0].m_ParamIndices.size() == 1 &&
                program.m_DeferredBounds[0].m_ParamIndices[0] == 1,
            "wrong deferred arguments");
    program.m_TraitsFinal = true;
    RecheckBounds(program, program.m_DeferredBounds[0]);
    Require(program.m_DeferredBounds.size() == 1 && k_Unit->m_Source->m_Diagnostics.empty(),
            "successful retry deferred again");
}
void TestFailureContext()
{
    const Program k_Program;
    Source source;
    Source caller;
    source.m_Text = "field";
    caller.m_Text = "use";
    ClearThreadBail();
    {
        const DeprecatedOwnerGuard k_Owner(&source);
        const DeprecatedOwnerGuard k_Nested(nullptr);
        const DeprecatedSuppressGuard k_Suppress;
        const DeprecatedSuppressGuard k_Keep(false);
        Require(DeprecatedOwnerGuard::Owner() == &source && DeprecatedSuppressGuard::Suppressed(), "nested owner lost");
        const VoidResultUse k_Callback(k_Program, caller, {1, 2}, nullptr, nullptr);
        VoidResultUse::Fail(k_Program, source, {2, 3}, ValueRequirement::Kind::Field);
    }
    bool stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(stopped && !DeprecatedSuppressGuard::Suppressed() && !DeprecatedOwnerGuard::Owner(),
            "deprecation scope leak");
    Require(caller.m_Diagnostics.size() == 1 && caller.m_Diagnostics.at(0).m_Span.m_Start == 1 &&
                caller.m_Diagnostics[0].m_Related.size() == 1 && source.m_Diagnostics.empty(),
            "error routed to wrong site");
    ClearThreadBail();
    VoidResultUse::Fail(k_Program, source, {2, 3}, ValueRequirement::Kind::Field);
    stopped = CurrentThreadBail() == ThreadBailKind::Stop;
    ClearThreadBail();
    Require(stopped && source.m_Diagnostics.size() == 1 &&
                source.m_Diagnostics[0].m_Message == "struct fields cannot have type void",
            "caller context escaped");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestConstruction();
        Agni::TestDeferredBounds();
        Agni::TestFailureContext();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
