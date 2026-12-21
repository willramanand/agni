#pragma once

#include <cstddef>
#include <filesystem>
#include <string_view>

namespace Agni
{
inline constexpr size_t k_CompilerIdSize = 64;

inline constexpr auto ValidCompilerId(std::string_view id) -> bool
{
    return id.size() == k_CompilerIdSize && id.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}

// Compatibility marker only. Never use the section to authenticate an executable.
auto CompilerHasIdentity(const std::filesystem::path& path, std::string_view expected) -> bool;
} // namespace Agni
