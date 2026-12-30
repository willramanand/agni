#pragma once

#include <llvm-c/Types.h>

#include "target/ObjectFormat.hpp"

namespace Agni
{

struct LlvmApi;
namespace LlvmInternal
{
void FunctionSections(const LlvmApi& api, LLVMModuleRef module, ObjectFormat format);
void CtorsToInitArray(const LlvmApi& api, LLVMModuleRef module);
} // namespace LlvmInternal

} // namespace Agni
