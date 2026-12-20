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
    const std::vector<GenericParam> k_Serial;
    const std::vector<GenericParam> k_WorkerParams;
    const std::vector<GenericParam> k_Inner;
    const Function k_Plain;
    {
        const TypeParameters k_Outer(program, k_Serial);
        ClearThreadBail();
        {
            const TypeParameters k_Inherited(program, k_Plain);
            Require(ActiveTypeParameters(program) == &k_Serial, "nongeneric function erased the outer scope");
            const TypeParameters k_Nested(program, k_Inner);
            Require(ActiveTypeParameters(program) == &k_Inner, "serial inner scope missing");
            SetThreadBail(ThreadBailKind::Stop);
        }
        const bool k_Stopped = CurrentThreadBail() == ThreadBailKind::Stop;
        ClearThreadBail();
        Require(k_Stopped && ActiveTypeParameters(program) == &k_Serial, "bail leaked a serial scope");
        BodyCheckContext worker;
        worker.m_TypeParameters = &k_WorkerParams;
        {
            const ScopedWorkerContext k_Current(worker);
            ClearThreadBail();
            {
                const TypeParameters k_Nested(program, k_Inner);
                Require(ActiveTypeParameters(program) == &k_Inner && program.m_TypeParameters == &k_Serial,
                        "worker scope touched serial state");
                DeferNonInstanceTask();
            }
            const bool k_Deferred = CurrentThreadBail() == ThreadBailKind::Deferred;
            ClearThreadBail();
            Require(k_Deferred && ActiveTypeParameters(program) == &k_WorkerParams,
                    "deferral leaked worker parameters");
        }
        Require(ActiveTypeParameters(program) == &k_Serial, "worker exit lost serial parameters");
    }
    Require(!program.m_TypeParameters, "outer scope not restored");
}

void TestNestedSlot()
{
    Program program;
    const std::vector<GenericParam> k_Outer;
    const std::vector<GenericParam> k_Inner;
    const std::vector<GenericParam> k_Child;
    BodyCheckContext parent;
    BodyCheckContext nested;
    parent.m_TypeParameters = &k_Outer;
    nested.m_TypeParameters = &k_Child;
    const ScopedWorkerContext k_Worker(parent);
    std::optional<TypeParameters> scope;
    scope.emplace(program, k_Inner);
    Require(ActiveTypeParameters(program) == &k_Inner, "wrong parent slot");
    {
        const ScopedWorkerContext k_Next(nested);
        scope.reset();
        Require(ActiveTypeParameters(program) == &k_Child && parent.m_TypeParameters == &k_Outer,
                "destructor restored the currently active worker instead of the "
                "captured slot");
    }
    Require(ActiveTypeParameters(program) == &k_Outer, "parent retained an expired binding");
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
