#pragma once

#include <string>

namespace Agni
{

namespace LlvmInternal
{
[[noreturn]]
void SinkError(const std::string& message);
auto Unsigiled(const std::string& spelled) -> std::string;
} // namespace LlvmInternal

} // namespace Agni
