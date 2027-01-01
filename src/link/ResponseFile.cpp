#include "link/ResponseFile.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "platform/Environment.hpp"
#include "platform/Files.hpp"

#ifdef _WIN32
#include <limits>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // IWYU pragma: keep
#endif

namespace Agni
{
namespace Fs = std::filesystem;

namespace
{
// The response file's bytes. LLVM tools (lld-link, ld.lld, clang, llvm-ar) read
// a response file without a BOM as UTF-8. Preserve already-valid UTF-8 inputs
// verbatim; otherwise transcode Windows ACP -> UTF-8 (pure ASCII is identical).
// Must run per-argument BEFORE quoting so DBCS trail bytes (e.g. 0x5C) are
// never misinterpreted as backslash escapes and valid UTF-8 arguments are not
// tainted by ACP bytes in a different argument.
#ifdef _WIN32
auto IsAscii(std::string_view text) -> bool
{
    for (const char k_C : text)
    {
        if (static_cast<unsigned char>(k_C) >= 0x80U)
        {
            return false;
        }
    }
    return true;
}

auto ResponseFileBytes(const std::string& text) -> std::string
{
    if (IsAscii(text) || text.size() > static_cast<std::size_t>(std::numeric_limits<int>::max()))
    {
        return text;
    }
    const int k_Length = static_cast<int>(text.size());
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), k_Length, nullptr, 0) > 0)
    {
        return text;
    }
    const int k_WideSize = MultiByteToWideChar(CP_ACP, 0, text.data(), k_Length, nullptr, 0);
    if (k_WideSize <= 0)
    {
        return text;
    }
    std::wstring wide(static_cast<std::size_t>(k_WideSize), L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, text.data(), k_Length, wide.data(), k_WideSize) <= 0)
    {
        return text;
    }
    const int k_Utf8Size = WideCharToMultiByte(CP_UTF8, 0, wide.data(), k_WideSize, nullptr, 0, nullptr, nullptr);
    if (k_Utf8Size <= 0)
    {
        return text;
    }
    std::string utf8(static_cast<std::size_t>(k_Utf8Size), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), k_WideSize, utf8.data(), k_Utf8Size, nullptr, nullptr) <= 0)
    {
        return text;
    }
    return utf8;
}
#endif

auto ResolveFlavor(ResponseFileFlavor flavor) -> ResponseFileFlavor
{
    if (flavor != ResponseFileFlavor::Host)
    {
        return flavor;
    }
#ifdef _WIN32
    return ResponseFileFlavor::Windows;
#else
    return ResponseFileFlavor::Gnu;
#endif
}
} // namespace

auto LinkResponseThreshold() -> std::size_t
{
    constexpr std::size_t k_Fallback = 30000;
    const auto k_Raw = TryEnvironmentValue("AGNI_INTERNAL_LINK_RSP_THRESHOLD");
    if (!k_Raw || !*k_Raw || (*k_Raw)->empty())
    {
        return k_Fallback;
    }
    const char* value = (*k_Raw)->c_str();
    // strtoull skips leading spaces and accepts a sign (" -1" wraps): digits
    // only.
    if (*value < '0' || *value > '9')
    {
        return k_Fallback;
    }
    char* end = nullptr;
    errno = 0;
    const auto k_Parsed = std::strtoull(value, &end, 10);
    if (errno != 0 || *end != '\0')
    {
        return k_Fallback;
    }
    return static_cast<std::size_t>(k_Parsed);
}

auto ResponseFileArgument(std::string_view argument) -> std::string
{
    return ResponseFileArgument(argument, ResponseFileFlavor::Host);
}

auto ResponseFileArgument(std::string_view argument, ResponseFileFlavor flavor) -> std::string
{
#ifdef _WIN32
    std::string normalized;
    if (!IsAscii(argument))
    {
        normalized = ResponseFileBytes(std::string(argument));
        argument = normalized;
    }
#endif
    const ResponseFileFlavor k_Resolved = ResolveFlavor(flavor);
    std::string quoted = "\"";
    if (k_Resolved == ResponseFileFlavor::Windows)
    {
        // CommandLineToArgvW rules (LLVM's Windows tokenizer, lld-link's default): 2n
        // backslashes + quote -> n backslashes and a toggle, 2n+1 + quote -> n and a
        // literal quote; other backslashes are literal.
        std::size_t slashes = 0;
        for (const char k_C : argument)
        {
            if (k_C == '\\')
            {
                ++slashes;
                continue;
            }
            quoted.append(slashes * (k_C == '"' ? 2 : 1), '\\');
            slashes = 0;
            if (k_C == '"')
            {
                quoted += '\\';
            }
            quoted += k_C;
        }
        quoted.append(slashes * 2, '\\');
    }
    else
    {
        // GNU rules (Clang driver, ld.lld, and llvm-ar on every host): inside double
        // quotes a backslash escapes the next character (including newline/quote/backslash).
        for (const char k_C : argument)
        {
            if (k_C == '\\' || k_C == '"')
            {
                quoted += '\\';
            }
            quoted += k_C;
        }
    }
    quoted += '"';
    return quoted;
}

auto WithResponseFile(std::vector<std::string> arguments, const Fs::path& responseFile, ResponseFileFlavor flavor)
    -> std::expected<std::vector<std::string>, std::string>
{
    if (arguments.empty())
    {
        return arguments;
    }
    // The joined length as the command line holds it: each argument quoted,
    // space-separated (the response file's newline separators count the same).
    std::string listed;
    for (std::size_t i = 1; i < arguments.size(); ++i)
    {
        listed += ResponseFileArgument(arguments[i], flavor);
        listed += '\n';
    }
    const std::size_t k_Joined = ResponseFileArgument(arguments[0], flavor).size() + listed.size();
    if (k_Joined <= LinkResponseThreshold())
    {
        return arguments;
    }
    if (const auto k_Written = TryWriteWholeFile(responseFile, listed); !k_Written)
    {
        return std::unexpected(k_Written.error());
    }
    return std::vector<std::string>{arguments[0], "@" + responseFile.string()};
}

} // namespace Agni
