#include "sema/body/WorkerContext.hpp"

#include <cstdint>
#include <exception>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <utility>

#include "diagnostics/Recovery.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/InstanceRequest.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{
namespace
{
void Require(bool ok, const char* message)
{
    if (!ok)
    {
        throw std::runtime_error(message);
    }
}

void TestWorkerLifetime()
{
    Program program;
    Unit home;
    const Unit k_Other;
    Source canonical;
    Source worker;
    home.m_Source = &canonical;
    program.m_AliasResultPositions = 17;
    BodyCheckContext context;
    context.m_Unit = &home;
    context.m_TaskSource = &worker;
    context.m_BaseAliasResultPositions = SIZE_MAX - 2;
    context.m_DeltaAliasResultPositions = 4;
    Require(ActiveWorkerLayouts() == nullptr && ActiveUnitSource(home) == &canonical, "serial source routed to worker");
    {
        const ScopedWorkerContext k_Install(context);
        Require(ActiveUnitSource(home) == &worker && ActiveWorkerLayouts() == &context.m_LayoutCache,
                "worker did not own diagnostics and layouts");
        Require(ActiveAliasResultPositions(program) == SIZE_MAX, "worker result budget wrapped");
        ActiveTypeNesting(program) = 3;
        Require(context.m_TypeNesting == 3 && program.m_TypeNesting == 0, "worker wrote shared type state");
        bool separate = false;
        std::thread sibling(
            [&]
            {
                separate = ActiveWorkerLayouts() == nullptr && ActiveUnitSource(home) == &canonical;
            });
        sibling.join();
        Require(separate, "worker context leaked across threads");
        BodyCheckContext nested;
        ClearThreadBail();
        {
            const ScopedWorkerContext k_Inner(nested);
            DeferredInstanceRequest request;
            request.m_Kind = DeferredInstanceRequest::Kind::Tuple;
            request.m_CanonicalKey = "T";
            DeferInstanceTask(std::move(request));
        }
        const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
        ClearThreadBail();
        Require(k_Deferred && nested.m_MissRequest &&
                    nested.m_MissRequest->m_Kind == DeferredInstanceRequest::Kind::Tuple &&
                    nested.m_MissRequest->m_CanonicalKey == "T" && !nested.m_DeferNonInstance,
                "instance deferral lost request");
        Require(ActiveWorkerLayouts() == &context.m_LayoutCache, "unwinding failed to restore outer worker");
        context.m_MissRequest.emplace();
        ClearThreadBail();
        Require(ActiveUnitSource(k_Other) == nullptr && CurrentThreadBail() == ThreadBailKind::Deferred,
                "foreign diagnostic did not defer");
        ClearThreadBail();
        Require(context.m_DeferNonInstance && !context.m_MissRequest, "foreign source retained a stale request");
    }
    Require(ActiveWorkerLayouts() == nullptr && ActiveUnitSource(home) == &canonical &&
                ActiveAliasResultPositions(program) == 17,
            "serial context not restored");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestWorkerLifetime();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
