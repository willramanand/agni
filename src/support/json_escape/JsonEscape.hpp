#pragma once

#include <string>
#include <string_view>

namespace Agni::Support
{

// Append one quoted JSON string. The input must not alias the output buffer.
void AppendJsonString(std::string& out, std::string_view value) noexcept;

[[nodiscard]]
auto JsonString(std::string_view value) noexcept -> std::string;

} // namespace Agni::Support
