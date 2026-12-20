#include <llvm-c/Types.h>

#include <cstddef>
#include <cstdio>
#include <exception>
#include <string>
#include <string_view>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/Ownership.hpp"
#include "target.hpp"

namespace
{
std::string g_Events;

auto ObserveDisposal() -> Agni::LlvmApi
{
    auto api = Agni::GetLlvmApi();
    api.m_LlvmDisposeBuilder = [](LLVMBuilderRef builder)
    {
        g_Events.push_back('b');
        Agni::GetLlvmApi().m_LlvmDisposeBuilder(builder);
    };
    api.m_LlvmDisposeModule = [](LLVMModuleRef module)
    {
        g_Events.push_back('m');
        Agni::GetLlvmApi().m_LlvmDisposeModule(module);
    };
    return api;
}

auto InterruptedConstruction() -> bool
{
    g_Events.clear();
    const auto api = ObserveDisposal();
    // A missing runtime attribute fails after both instruction builders exist.
    api.m_LlvmGetEnumAttributeKindForName = [](const char*, std::size_t)
    {
        return 0U;
    };
    std::string err;
    {
        const Agni::LlvmModule k_Owner(api);
        const Agni::LlvmSink k_Failed(api, k_Owner.m_Context, "interrupted", Agni::host_target(), true);
        err = k_Failed.Error();
    }
    return err.find("LLVM has no attribute") != std::string_view::npos && g_Events == "bbm";
}

auto Transfer() -> bool
{
    g_Events.clear();
    const auto api = ObserveDisposal();
    {
        Agni::LlvmModule owner(api);
        {
            Agni::LlvmSink sink(api, owner.m_Context, "transfer", Agni::host_target(), true);
            owner.m_Module = sink.TakeModule();
        }
        if (!owner.m_Module || g_Events != "bb")
        {
            return false;
        }
    }
    return g_Events == "bbm";
}
} // namespace

auto main() -> int
{
    try
    {
        if (!InterruptedConstruction())
        {
            std::fprintf(stderr, "interrupted construction released '%s', expected 'bbm'\n", g_Events.c_str());
            return 1;
        }
        if (!Transfer())
        {
            std::fprintf(stderr, "transferred module disposal order '%s'\n", g_Events.c_str());
            return 1;
        }
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "%s\n", e.what());
        return 1;
    }
}
