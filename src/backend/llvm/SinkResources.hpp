#pragma once

#include <llvm-c/Types.h>

#include "backend/llvm/LlvmApi.hpp"

namespace Agni
{

namespace LlvmInternal
{
// Own every C handle created during sink construction, even if setup of
// runtime declarations throws before the enclosing sink is fully built.
struct SinkResources
{
    explicit SinkResources(const LlvmApi& llvm) : m_Api(llvm)
    {
    }
    SinkResources(const SinkResources&) = delete;
    auto operator=(const SinkResources&) -> SinkResources& = delete;
    ~SinkResources();
    auto TakeModule() -> LLVMModuleRef;

    const LlvmApi& m_Api;
    LLVMModuleRef m_Module = nullptr;
    LLVMBuilderRef m_Builder = nullptr;
    LLVMBuilderRef m_FrameBuilder = nullptr;
    LLVMDIBuilderRef m_Di = nullptr;
};
} // namespace LlvmInternal

} // namespace Agni
