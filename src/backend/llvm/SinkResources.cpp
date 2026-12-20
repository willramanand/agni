#include "backend/llvm/SinkResources.hpp"

#include <llvm-c/Types.h>

#include <utility>

namespace Agni
{

namespace LlvmInternal
{
SinkResources::~SinkResources()
{
    if (m_Di)
    {
        m_Api.m_LlvmDisposeDiBuilder(m_Di);
    }
    if (m_FrameBuilder)
    {
        m_Api.m_LlvmDisposeBuilder(m_FrameBuilder);
    }
    if (m_Builder)
    {
        m_Api.m_LlvmDisposeBuilder(m_Builder);
    }
    if (m_Module)
    {
        m_Api.m_LlvmDisposeModule(m_Module);
    }
}
auto SinkResources::TakeModule() -> LLVMModuleRef
{
    if (m_Di)
    {
        m_Api.m_LlvmdiBuilderFinalize(m_Di);
        m_Api.m_LlvmDisposeDiBuilder(m_Di);
        m_Di = nullptr;
    }
    return std::exchange(m_Module, nullptr);
}
} // namespace LlvmInternal

} // namespace Agni
