#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "base/Interner.hpp"

namespace Agni
{

struct StringHash
{
    // Heterogeneous lookup requires this exact standard library spelling.
    // NOLINTNEXTLINE(readability-identifier-naming)
    using is_transparent = void;
    auto operator()(std::string_view sv) const noexcept -> size_t
    {
        return std::hash<std::string_view>{}(sv);
    }
    auto operator()(const std::string& s) const noexcept -> size_t
    {
        return std::hash<std::string_view>{}(s);
    }
    auto operator()(const char* s) const noexcept -> size_t
    {
        return std::hash<std::string_view>{}(s);
    }
    auto operator()(InternedString s) const noexcept -> size_t
    {
        return std::hash<std::string_view>{}(s.Str());
    }
};
template <typename Value>
using StringUnorderedMap = std::unordered_map<std::string, Value, StringHash, std::equal_to<>>;

} // namespace Agni
