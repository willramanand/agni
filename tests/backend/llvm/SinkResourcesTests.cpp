#include <llvm-c/Types.h>

#include <array>
#include <cstddef>
#include <cstdio>
#include <string>
#include <string_view>
#include <type_traits>

#include "backend/llvm/LlvmApi.hpp"
#include "backend/llvm/LlvmSink.hpp"
#include "backend/llvm/Ownership.hpp"
#include "Target.hpp"

namespace
{
struct EventLog
{
    std::array<char, 64> m_Data{};
    std::size_t m_Size = 0;

    void Clear() noexcept
    {
        m_Size = 0;
        m_Data[0] = '\0';
    }
    void Push(char ch) noexcept
    {
        if (m_Size + 1 < m_Data.size())
        {
            m_Data[m_Size++] = ch;
            m_Data[m_Size] = '\0';
        }
    }
    [[nodiscard]]
    auto View() const noexcept -> std::string_view
    {
        return {m_Data.data(), m_Size};
    }
    [[nodiscard]]
    auto CStr() const noexcept -> const char*
    {
        return m_Data.data();
    }
};
static_assert(std::is_trivially_destructible_v<EventLog>);

auto Events() -> EventLog&
{
    static EventLog events;
    return events;
}

auto ObserveDisposal() -> Agni::LlvmApi
{
    auto api = Agni::GetLlvmApi();
    api.m_LlvmDisposeBuilder = [](LLVMBuilderRef builder)
    {
        Events().Push('b');
        Agni::GetLlvmApi().m_LlvmDisposeBuilder(builder);
    };
    api.m_LlvmDisposeModule = [](LLVMModuleRef module)
    {
        Events().Push('m');
        Agni::GetLlvmApi().m_LlvmDisposeModule(module);
    };
    return api;
}

auto InterruptedConstruction() -> bool
{
    Events().Clear();
    auto api = ObserveDisposal();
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
    return err.find("LLVM has no attribute") != std::string_view::npos && Events().View() == "bbm";
}

auto Transfer() -> bool
{
    Events().Clear();
    const auto k_Api = ObserveDisposal();
    {
        Agni::LlvmModule owner(k_Api);
        {
            Agni::LlvmSink sink(k_Api, owner.m_Context, "transfer", Agni::host_target(), true);
            owner.m_Module = sink.TakeModule();
        }
        if (!owner.m_Module || Events().View() != "bb")
        {
            return false;
        }
    }
    return Events().View() == "bbm";
}
} // namespace

auto main() -> int
{
    if (!InterruptedConstruction())
    {
        std::fprintf(stderr, "interrupted construction released '%s', expected 'bbm'\n", Events().CStr());
        return 1;
    }
    if (!Transfer())
    {
        std::fprintf(stderr, "transferred module disposal order '%s'\n", Events().CStr());
        return 1;
    }
    return 0;
}
