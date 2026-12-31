#include "link/LinkOptions.hpp"

#include <algorithm>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "config.hpp"
#include "link/FlagMatch.hpp"
#include "NativeTools.hpp"
#include "platform/Environment.hpp"

namespace Agni
{
namespace Fs = std::filesystem;

namespace LinkInternal
{
namespace
{
auto AsciiLower(char c) -> char
{
    const auto k_U = static_cast<unsigned char>(c);
    return (k_U >= 'A' && k_U <= 'Z') ? static_cast<char>(k_U + ('a' - 'A')) : static_cast<char>(k_U);
}
} // namespace
auto AsciiIContains(std::string_view haystack, std::string_view needle) -> bool
{
    if (needle.empty())
    {
        return true;
    }
    if (haystack.size() < needle.size())
    {
        return false;
    }
    for (std::size_t i = 0; i + needle.size() <= haystack.size(); ++i)
    {
        bool match = true;
        for (std::size_t j = 0; j < needle.size(); ++j)
        {
            if (AsciiLower(haystack[i + j]) != AsciiLower(needle[j]))
            {
                match = false;
                break;
            }
        }
        if (match)
        {
            return true;
        }
    }
    return false;
}

auto AsciiIStartsWith(std::string_view text, std::string_view prefix) -> bool
{
    if (text.size() < prefix.size())
    {
        return false;
    }
    for (std::size_t i = 0; i < prefix.size(); ++i)
    {
        if (AsciiLower(text[i]) != AsciiLower(prefix[i]))
        {
            return false;
        }
    }
    return true;
}
auto LinkIncrementalDisabledByEnv() -> bool
{
    const auto k_Value = TryAgniEnv("NO_INCREMENTAL");
    return k_Value && *k_Value && !(*k_Value)->empty() && **k_Value != "0";
}
} // namespace LinkInternal
auto SanitizerLinkArguments(std::string_view set) -> std::expected<std::vector<std::string>, std::string>
{
    static const char* const k_Address[] = {AGNI_LINK_ASAN_ARGUMENTS nullptr};
    static const char* const k_Fuzzer[] = {AGNI_LINK_FUZZER_ARGUMENTS nullptr};
    static const char* const k_Both[] = {AGNI_LINK_ASAN_FUZZER_ARGUMENTS nullptr};
    static const char* const k_Thread[] = {AGNI_LINK_TSAN_ARGUMENTS nullptr};
    const char* const* captured = set == "address"          ? k_Address
                                  : set == "fuzzer"         ? k_Fuzzer
                                  : set == "address,fuzzer" ? k_Both
                                  : set == "thread"         ? k_Thread
                                                            : nullptr;
    std::vector<std::string> arguments;
    for (const auto* const* at = captured; at && *at; ++at)
    {
        auto resolved = NativeTools::SanitizerArgument(*at);
        if (!resolved)
        {
            return std::unexpected("missing compiler-rt for selected AGNI_CLANG");
        }
        arguments.push_back(std::move(*resolved));
    }
    // R8.2 slice 2 (D884): the sanitizer runtime archives carry SHT_LLVM_ADDRSIG
    // sections lld cannot use (sh_link 0), and `--icf=safe` warns once per such
    // section (~126 lines per link). Folding buys nothing in a sanitized build:
    // the later `--icf=none` wins.
    static const char* const k_Base[] = {AGNI_LINK_ARGUMENTS nullptr};
    const bool k_SafeIcf = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                       [](const char* a)
                                       {
                                           return std::string_view(a) == "--icf=safe";
                                       });
    // Only when a runtime is actually linked: a set this toolchain did not
    // capture (empty list) links unsanitized, so the base `--icf=safe` stays.
    if (!arguments.empty() && k_SafeIcf)
    {
        arguments.emplace_back("--icf=none");
    }
    return arguments;
}

auto ProfileRuntimeLinkArguments(std::string_view os) -> std::expected<std::vector<std::string>, std::string>
{
    const auto k_Runtime = NativeTools::ProfileRuntime();
    if (k_Runtime.empty())
    {
        return std::unexpected(
            "missing LLVM profile runtime archive (clang_rt.profile); install LLVM compiler-rt or set "
            "AGNI_PROFILE_RUNTIME");
    }
    std::vector<std::string> arguments;
    if (os == "linux")
    {
        arguments.emplace_back("--undefined=__llvm_profile_runtime");
        arguments.push_back(k_Runtime.string());
        static const char* const k_Base[] = {AGNI_LINK_ARGUMENTS nullptr};
        const bool k_SafeIcf = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                           [](const char* a)
                                           {
                                               return std::string_view(a) == "--icf=safe";
                                           });
        if (k_SafeIcf)
        {
            arguments.emplace_back("--icf=none");
        }
    }
    else
    {
        arguments.push_back(k_Runtime.string());
    }
    return arguments;
}

auto ReleaseLinkArguments(int optLevel) -> std::vector<std::string>
{
#ifdef _WIN32
    return ReleaseLinkArguments("windows", optLevel);
#elif defined(__APPLE__)
    return ReleaseLinkArguments("macos", optLevel);
#else
    return ReleaseLinkArguments("linux", optLevel);
#endif
}

auto ReleaseLinkArguments(std::string_view os, int optLevel) -> std::vector<std::string>
{
    if (optLevel > 1)
    {
        return {};
    }
    static const char* const k_Base[] = {AGNI_LINK_ARGUMENTS nullptr};
#ifdef _WIN32
    constexpr std::string_view k_HostOs = "windows";
#elif defined(__APPLE__)
    constexpr std::string_view k_HostOs = "macos";
#else
    constexpr std::string_view k_HostOs = "linux";
#endif
    if (os == "windows")
    {
        if (k_HostOs != "windows")
        {
            return {"/OPT:NOICF"};
        }
        auto asciiIequals = [](std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                const auto k_Ca = static_cast<unsigned char>(a[i]);
                const auto k_Cb = static_cast<unsigned char>(b[i]);
                const char k_La =
                    (k_Ca >= 'A' && k_Ca <= 'Z') ? static_cast<char>(k_Ca + ('a' - 'A')) : static_cast<char>(k_Ca);
                const char k_Lb =
                    (k_Cb >= 'A' && k_Cb <= 'Z') ? static_cast<char>(k_Cb + ('a' - 'A')) : static_cast<char>(k_Cb);
                if (k_La != k_Lb)
                {
                    return false;
                }
            }
            return true;
        };
        const bool k_HasIcf = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                          [&](const char* a)
                                          {
                                              return asciiIequals(a, "/OPT:ICF") || asciiIequals(a, "-OPT:ICF");
                                          });
        if (k_HasIcf)
        {
            return {"/OPT:NOICF"};
        }
        return {};
    }
    if (os == "linux")
    {
        if (k_HostOs != "linux")
        {
            return {"--icf=none"};
        }
        const bool k_HasIcf = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                          [](const char* a)
                                          {
                                              return std::string_view(a) == "--icf=safe";
                                          });
        if (k_HasIcf)
        {
            return {"--icf=none"};
        }
    }
    return {};
}

auto DeadStripLinkArguments(std::string_view os, bool debugEnabled) -> std::vector<std::string>
{
    static const char* const k_Base[] = {AGNI_LINK_ARGUMENTS nullptr};
    if (os == "windows")
    {
        auto asciiIequals = [](std::string_view a, std::string_view b)
        {
            if (a.size() != b.size())
            {
                return false;
            }
            for (std::size_t i = 0; i < a.size(); ++i)
            {
                const auto k_Ca = static_cast<unsigned char>(a[i]);
                const auto k_Cb = static_cast<unsigned char>(b[i]);
                const char k_La =
                    (k_Ca >= 'A' && k_Ca <= 'Z') ? static_cast<char>(k_Ca + ('a' - 'A')) : static_cast<char>(k_Ca);
                const char k_Lb =
                    (k_Cb >= 'A' && k_Cb <= 'Z') ? static_cast<char>(k_Cb + ('a' - 'A')) : static_cast<char>(k_Cb);
                if (k_La != k_Lb)
                {
                    return false;
                }
            }
            return true;
        };
        const bool k_HasOptRef = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                             [&](const char* a)
                                             {
                                                 return asciiIequals(a, "/OPT:REF") || asciiIequals(a, "-OPT:REF");
                                             });
        if (debugEnabled || !k_HasOptRef)
        {
            return {"/OPT:REF"};
        }
    }
    else if (os == "linux")
    {
        const bool k_HasGc = std::any_of(std::begin(k_Base), std::end(k_Base) - 1,
                                         [](const char* a)
                                         {
                                             return std::string_view(a) == "--gc-sections";
                                         });
        if (!k_HasGc)
        {
            return {"--gc-sections"};
        }
    }
    return {};
}

auto LinkerThreadArguments(std::string_view os, std::size_t threads) -> std::vector<std::string>
{
    if (threads == 0)
    {
        return {};
    }
    const std::string k_LinkerName = NativeTools::Linker().filename().string();
    if (!LinkInternal::AsciiIContains(k_LinkerName, "lld"))
    {
        return {};
    }
    if (os == "windows")
    {
        return {"/threads:" + std::to_string(threads)};
    }
    if (os == "linux")
    {
        return {"--threads=" + std::to_string(threads)};
    }
    return {};
}

auto ThinLtoCacheArguments(std::string_view os, const Fs::path& cacheDir, bool incremental) -> std::vector<std::string>
{
    if (!incremental || cacheDir.empty() || LinkInternal::LinkIncrementalDisabledByEnv())
    {
        return {};
    }
    const std::string k_LinkerName = NativeTools::Linker().filename().string();
    if (!LinkInternal::AsciiIContains(k_LinkerName, "lld"))
    {
        return {};
    }
    if (os == "windows")
    {
        return {"/lldltocache:" + cacheDir.string()};
    }
    if (os == "macos" || os == "darwin")
    {
        return {"-cache_path_lto", cacheDir.string()};
    }
    return {"--thinlto-cache-dir=" + cacheDir.string()};
}

auto AsanRuntimeDll() -> Fs::path
{
    return NativeTools::RuntimeFile(AGNI_ASAN_DLL);
}

} // namespace Agni
