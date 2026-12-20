#pragma once

#include <llvm-c/Error.h>
#include <llvm-c/Types.h>

#include <string>
#include <string_view>

#include "backend/llvm/LlvmApi.hpp"

namespace Agni
{

// The C binding table supplies the matching deleter for each owned result.
// Borrowed references and buffers consumed by the legacy parser stay outside
// this type. In particular, the pass error and message allocators differ.
template <class Handle, class Dispose>
struct OwnedLlvm
{
    OwnedLlvm(Handle value, Dispose deleter) : m_Handle(value), m_Dispose(deleter)
    {
    }
    OwnedLlvm(const OwnedLlvm&) = delete;
    auto operator=(const OwnedLlvm&) -> OwnedLlvm& = delete;
    ~OwnedLlvm()
    {
        if (m_Handle)
        {
            m_Dispose(m_Handle);
        }
    }

    Handle m_Handle;
    Dispose m_Dispose;
};

struct LlvmModule
{
    explicit LlvmModule(const LlvmApi& llvm) : m_Api(llvm), m_Context(llvm.m_LlvmContextCreate())
    {
    }
    LlvmModule(const LlvmModule&) = delete;
    auto operator=(const LlvmModule&) -> LlvmModule& = delete;
    ~LlvmModule()
    {
        if (m_Module)
        {
            m_Api.m_LlvmDisposeModule(m_Module);
        }
        m_Api.m_LlvmContextDispose(m_Context);
    }

    const LlvmApi& m_Api;
    LLVMContextRef m_Context;
    LLVMModuleRef m_Module = nullptr;
};

// The caller retains this buffer throughout a borrowing IR parse.
struct LlvmBuffer
{
    LlvmBuffer(const LlvmApi& llvm, std::string_view text, const std::string& name)
        : m_Api(llvm),
          m_Buffer(m_Api.m_LlvmCreateMemoryBufferWithMemoryRangeCopy(text.data(), text.size(), name.c_str()))
    {
    }
    LlvmBuffer(const LlvmBuffer&) = delete;
    auto operator=(const LlvmBuffer&) -> LlvmBuffer& = delete;
    ~LlvmBuffer()
    {
        m_Api.m_LlvmDisposeMemoryBuffer(m_Buffer);
    }

    const LlvmApi& m_Api;
    LLVMMemoryBufferRef m_Buffer;
};

inline auto TakeLlvmMessage(const LlvmApi& api, char* text, std::string_view fallback = "unknown LLVM error")
    -> std::string
{
    const OwnedLlvm k_Owner(text, api.m_LlvmDisposeMessage);
    return text ? std::string(text) : std::string(fallback);
}

inline auto TakePassError(const LlvmApi& api, LLVMErrorRef error, std::string_view fallback) -> std::string
{
    const OwnedLlvm k_Owner(api.m_LlvmGetErrorMessage(error), api.m_LlvmDisposeErrorMessage);
    return k_Owner.m_Handle ? std::string(k_Owner.m_Handle) : std::string(fallback);
}

} // namespace Agni
