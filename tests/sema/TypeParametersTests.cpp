#include "sema/generics/TypeParameters.hpp"

#include <exception>
#include <iostream>
#include <optional>
#include <vector>

#include "CheckedModule.hpp"
#include "diagnostics/Recovery.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Program.hpp"
#include "sema/body/WorkerContext.hpp"

namespace Agni
{
namespace
{
using Testing::Require;

void TestRestoration()
{
    Program program;
    std::vector<GenericParam> serial;
    std::vector<GenericParam> workerParams;
    std::vector<GenericParam> inner;
    Function plain;
    {
        const TypeParameters k_Outer(program, serial);
        ClearThreadBail();
        {
            const TypeParameters k_Inherited(program, plain);
            Require(ActiveTypeParameters(program) == &serial, "nongeneric function erased the outer scope");
            const TypeParameters k_Nested(program, inner);
            Require(ActiveTypeParameters(program) == &inner, "serial inner scope missing");
            SetThreadBail(ThreadBailKind::Stop);
        }
        const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
        ClearThreadBail();
        Require(k_Stopped && ActiveTypeParameters(program) == &serial, "bail leaked a serial scope");
        BodyCheckContext worker;
        worker.m_TypeParameters = &workerParams;
        {
            const ScopedWorkerContext k_Current(worker);
            ClearThreadBail();
            {
                const TypeParameters k_Nested(program, inner);
                Require(ActiveTypeParameters(program) == &inner && program.m_TypeParameters == &serial,
                        "worker scope touched serial state");
                DeferNonInstanceTask();
            }
            const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
            ClearThreadBail();
            Require(k_Deferred && ActiveTypeParameters(program) == &workerParams, "deferral leaked worker parameters");
        }
        Require(ActiveTypeParameters(program) == &serial, "worker exit lost serial parameters");
    }
    Require(!program.m_TypeParameters, "outer scope not restored");
}

void TestNestedSlot()
{
    Program program;
    std::vector<GenericParam> outer, inner, child;
    BodyCheckContext parent;
    BodyCheckContext nested;
    parent.m_TypeParameters = &outer;
    nested.m_TypeParameters = &child;
    const ScopedWorkerContext k_Worker(parent);
    std::optional<TypeParameters> scope;
    scope.emplace(program, inner);
    Require(ActiveTypeParameters(program) == &inner, "wrong parent slot");
    {
        const ScopedWorkerContext k_Next(nested);
        scope.reset();
        Require(ActiveTypeParameters(program) == &child && parent.m_TypeParameters == &outer,
                "destructor restored the currently active worker instead of the "
                "captured slot");
    }
    Require(ActiveTypeParameters(program) == &outer, "parent retained an expired binding");
}
} // namespace
} // namespace Agni
auto main() -> int
{
    try
    {
        Agni::TestRestoration();
        Agni::TestNestedSlot();
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
