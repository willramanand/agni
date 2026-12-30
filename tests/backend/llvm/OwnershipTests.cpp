#include "backend/llvm/Ownership.hpp"

#include <llvm-c/Error.h>
#include <llvm-c/Types.h>

#include <array>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <string>
#include <string_view>
#include <type_traits>

#include "backend/llvm/LlvmApi.hpp"

namespace
{
using Agni::LlvmApi;
using Agni::LlvmBuffer;
using Agni::LlvmModule;

static_assert(!std::is_copy_constructible_v<LlvmModule>);
static_assert(!std::is_move_constructible_v<LlvmBuffer>);
static_assert(!std::is_copy_assignable_v<Agni::OwnedLlvm<char*, void (*)(char*)>>);

struct EventLog
{
    std::array<char, 64> m_Data{};
    std::size_t m_Size = 0;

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
};
static_assert(std::is_trivially_destructible_v<EventLog>);

auto Events() -> EventLog&
{
    static EventLog events;
    return events;
}
auto DiagnosticBuffer() -> char*
{
    static char diagnostic[] = "test message";
    return diagnostic;
}

// Never dereference these opaque handles. Only the matching callbacks see them.
auto FakeContext() -> LLVMContextRef
{
    static int tag = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): LLVM-C opaque struct pointer sentinel
    return reinterpret_cast<LLVMContextRef>(&tag);
}
auto FakeModule() -> LLVMModuleRef
{
    static int tag = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): LLVM-C opaque struct pointer sentinel
    return reinterpret_cast<LLVMModuleRef>(&tag);
}
auto FakeBuffer() -> LLVMMemoryBufferRef
{
    static int tag = 0;
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): LLVM-C opaque struct pointer sentinel
    return reinterpret_cast<LLVMMemoryBufferRef>(&tag);
}

auto TestTable() -> LlvmApi
{
    LlvmApi api;
    api.m_LlvmContextCreate = []
    {
        Events().Push('C');
        return FakeContext();
    };
    api.m_LlvmContextDispose = [](LLVMContextRef ptr)
    {
        Events().Push(ptr == FakeContext() ? 'c' : '?');
    };
    api.m_LlvmDisposeModule = [](LLVMModuleRef ptr)
    {
        Events().Push(ptr == FakeModule() ? 'm' : '?');
    };
    api.m_LlvmCreateMemoryBufferWithMemoryRangeCopy = [](const char* data, std::size_t count, const char* name)
    {
        Events().Push(count == 3 && std::memcmp(data, "a\0b", 3) == 0 && std::strcmp(name, "sample") == 0 ? 'B' : '?');
        return FakeBuffer();
    };
    api.m_LlvmDisposeMemoryBuffer = [](LLVMMemoryBufferRef ptr)
    {
        Events().Push(ptr == FakeBuffer() ? 'b' : '?');
    };
    api.m_LlvmDisposeMessage = [](char* ptr)
    {
        Events().Push(ptr == DiagnosticBuffer() ? 'd' : '?');
    };
    api.m_LlvmGetErrorMessage = [](LLVMErrorRef)
    {
        return DiagnosticBuffer();
    };
    api.m_LlvmDisposeErrorMessage = [](char* ptr)
    {
        Events().Push(ptr == DiagnosticBuffer() ? 'e' : '?');
    };
    return api;
}
} // namespace

auto main() -> int
{
    const auto k_Api = TestTable();
    {
        const LlvmModule k_Empty(k_Api);
    }
    {
        LlvmModule built(k_Api);
        built.m_Module = FakeModule();
        const LlvmBuffer k_Input(k_Api, std::string("a\0b", 3), "sample");
    }
    if (Agni::TakeLlvmMessage(k_Api, DiagnosticBuffer()) != DiagnosticBuffer() ||
        Agni::TakeLlvmMessage(k_Api, nullptr) != "unknown LLVM error" ||
        Agni::TakeLlvmMessage(k_Api, nullptr, "no diagnostic") != "no diagnostic" ||
        !Agni::TakeLlvmMessage(k_Api, nullptr, "").empty() ||
        Agni::TakePassError(k_Api, nullptr, "fallback") != DiagnosticBuffer() || Events().View() != "CcCBbmcde")
    {
        std::cerr << "Unexpected LLVM ownership events " << Events().View() << '\n';
        return 1;
    }
}
