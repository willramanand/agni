#include "backend/llvm/Ownership.hpp"

#include <llvm-c/Error.h>
#include <llvm-c/Types.h>

#include <cstddef>
#include <cstring>
#include <iostream>
#include <string>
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

struct Interrupted
{
};
std::string g_Events;
char g_Diagnostic[] = "test message";

// Never dereference these opaque handles. Only the matching callbacks see them.
int g_Context;
int g_Module;
int g_Buffer;

auto TestTable() -> LlvmApi
{
    LlvmApi api;
    api.m_LlvmContextCreate = []
    {
        g_Events += 'C';
        return reinterpret_cast<LLVMContextRef>(&g_Context);
    };
    api.m_LlvmContextDispose = [](LLVMContextRef ptr)
    {
        g_Events += ptr == reinterpret_cast<LLVMContextRef>(&g_Context) ? 'c' : '?';
    };
    api.m_LlvmDisposeModule = [](LLVMModuleRef ptr)
    {
        g_Events += ptr == reinterpret_cast<LLVMModuleRef>(&g_Module) ? 'm' : '?';
    };
    api.m_LlvmCreateMemoryBufferWithMemoryRangeCopy = [](const char* data, std::size_t count, const char* name)
    {
        g_Events += count == 3 && std::memcmp(data, "a\0b", 3) == 0 && std::strcmp(name, "sample") == 0 ? 'B' : '?';
        return reinterpret_cast<LLVMMemoryBufferRef>(&g_Buffer);
    };
    api.m_LlvmDisposeMemoryBuffer = [](LLVMMemoryBufferRef ptr)
    {
        g_Events += ptr == reinterpret_cast<LLVMMemoryBufferRef>(&g_Buffer) ? 'b' : '?';
    };
    api.m_LlvmDisposeMessage = [](char* ptr)
    {
        g_Events += ptr == g_Diagnostic ? 'd' : '?';
    };
    api.m_LlvmGetErrorMessage = [](LLVMErrorRef)
    {
        return g_Diagnostic;
    };
    api.m_LlvmDisposeErrorMessage = [](char* ptr)
    {
        g_Events += ptr == g_Diagnostic ? 'e' : '?';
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
    try
    {
        LlvmModule built(k_Api);
        built.m_Module = reinterpret_cast<LLVMModuleRef>(&g_Module);
        const LlvmBuffer k_Input(k_Api, std::string("a\0b", 3), "sample");
        throw Interrupted{};
    }
    catch (const Interrupted&)
    {
    }
    if (Agni::TakeLlvmMessage(k_Api, g_Diagnostic) != g_Diagnostic ||
        Agni::TakeLlvmMessage(k_Api, nullptr) != "unknown LLVM error" ||
        Agni::TakeLlvmMessage(k_Api, nullptr, "no diagnostic") != "no diagnostic" ||
        !Agni::TakeLlvmMessage(k_Api, nullptr, "").empty() ||
        Agni::TakePassError(k_Api, nullptr, "fallback") != g_Diagnostic || g_Events != "CcCBbmcde")
    {
        std::cerr << "Unexpected LLVM ownership events " << g_Events << '\n';
        return 1;
    }
}
