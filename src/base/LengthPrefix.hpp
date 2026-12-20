#pragma once

#include <charconv>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace Agni
{

// Cache wire records and type identities use a decimal byte count.
inline void AppendLengthPrefixed(std::string& out, std::string_view bytes)
{
    char buf[32];
    const auto [k_Ptr, k_Ec] = std::to_chars(buf, buf + sizeof(buf) - 1, bytes.size());
    size_t len = k_Ec == std::errc{} ? static_cast<size_t>(k_Ptr - buf) : 0;
    buf[len++] = ':';
    out.append(buf, len);
    out.append(bytes);
}

// Consume one bounded byte string. Leave the unparsed suffix for the caller.
inline auto TakeLengthPrefixed(std::string_view& cur, size_t maxLen) -> std::optional<std::string_view>
{
    const size_t k_Colon = cur.find(':');
    if (k_Colon == std::string_view::npos || k_Colon == 0)
    {
        return std::nullopt;
    }
    const std::string_view k_LenSv = cur.substr(0, k_Colon);
    size_t len = 0;
    const auto [k_Ptr, k_Ec] = std::from_chars(k_LenSv.data(), k_LenSv.data() + k_LenSv.size(), len);
    if (k_Ec != std::errc{} || k_Ptr != k_LenSv.data() + k_LenSv.size() || len > maxLen)
    {
        return std::nullopt;
    }
    cur.remove_prefix(k_Colon + 1);
    if (len > cur.size())
    {
        return std::nullopt;
    }
    const std::string_view k_Out = cur.substr(0, len);
    cur.remove_prefix(len);
    return k_Out;
}

} // namespace Agni
