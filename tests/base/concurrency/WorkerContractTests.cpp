#include <atomic>
#include <cstddef>
#include <cstdio>
#include <string_view>
#include <thread>

#include "base/concurrency/WorkerLimits.hpp"
#include "base/concurrency/WorkerPool.hpp"
#include "platform/Crash.hpp"
#include "platform/FaultLine.hpp"
#include "stack.hpp"

namespace
{
auto NestedTasks(bool fallback) -> bool
{
    const auto k_Caller = std::this_thread::get_id();
    std::atomic<int> completed = 0;
    (void)Agni::RunFrontendPool(2, 4,
                                [&](std::size_t)
                                {
                                    const auto k_Thread = std::this_thread::get_id();
                                    if ((k_Thread == k_Caller) != fallback)
                                    {
                                        return false;
                                    }
                                    if (!fallback && Agni::current_stack_budget() != Agni::frontend_stack_size)
                                    {
                                        return false;
                                    }
                                    std::size_t visits = 0;
                                    std::size_t failedIndex = 5;
                                    Agni::RunPool(2, 5,
                                                  [&](std::size_t index)
                                                  {
                                                      if (k_Thread != std::this_thread::get_id() || index != visits++)
                                                      {
                                                          return false;
                                                      }
                                                      if (index == 2)
                                                      {
                                                          failedIndex = index;
                                                          return false;
                                                      }
                                                      return true;
                                                  });
                                    if (visits != 3 || failedIndex != 2)
                                    {
                                        return false;
                                    }
                                    ++completed;
                                    return true;
                                });
    return completed == 4;
}
auto RunWorkerContractTests(int argc, char* const* argv) -> int
{
    if (argc != 2)
    {
        return 2;
    }
    const std::string_view k_Mode = argv[1];
    if (k_Mode == "body-policy")
    {
        const auto k_Policy = Agni::ReadBodyWorkerPolicy(8);
        std::printf("%zu %zu %zu\n", k_Policy.Workers(0), k_Policy.Workers(3), k_Policy.Workers(20));
        return 0;
    }
    if (k_Mode == "nested" || k_Mode == "fallback")
    {
        return NestedTasks(k_Mode == "fallback") ? 0 : 1;
    }
    if (k_Mode == "line")
    {
        Agni::SetFaultLineWidth(130);
        Agni::ClearFaultLine();
        Agni::ClearFaultLine();
        return Agni::FaultReported() ? 0 : 1;
    }
    Agni::CrashEnvelope envelope;
    envelope.m_Crash = "guarded worker\n";
    envelope.m_FatalPrefix = "reason=\"";
    envelope.m_FatalSuffix = "\"\n";
    envelope.m_Json = true;
    {
        const Agni::CrashGuard k_Guard(envelope);
        if (k_Mode == "worker")
        {
            const auto k_Caller = std::this_thread::get_id();
            Agni::RunPoolUnthrottled(2, 2,
                                     [&](std::size_t i)
                                     {
                                         if (i == 0 && std::this_thread::get_id() != k_Caller)
                                         {
                                             Agni::RaiseCrashForTest();
                                         }
                                         return true;
                                     });
            return 1;
        }
        if (k_Mode == "guarded")
        {
            Agni::CrashFatalError("a\nb");
        }
    }
    if (k_Mode == "restored")
    {
        Agni::CrashFatalError("a\nb");
    }
    return 2;
}

} // namespace

// NOLINTNEXTLINE(misc-const-correctness) -- Standard C++ main signature requires char**.
auto main(int argc, char** argv) -> int
{
    return RunWorkerContractTests(argc, argv);
}
