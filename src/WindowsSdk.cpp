#include "NativeTools.hpp"
#include "platform/Environment.hpp"
#include "platform/Subprocess.hpp"

#include <array>
#include <charconv>
#include <fstream>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace Agni::NativeTools
{
namespace
{

using Version = std::array<unsigned, 4>;

auto ParseVersion(std::string_view name) -> Version
{
    Version result{};
    for (size_t i = 0; i != result.size(); ++i)
    {
        const auto* begin = name.data();
        const auto* end = begin + name.size();
        const auto k_Part = std::from_chars(begin, end, result[i]);
        if (k_Part.ec != std::errc())
        {
            return {};
        }
        if (k_Part.ptr == end)
        {
            return result;
        }
        if (*k_Part.ptr != '.')
        {
            return {};
        }
        name.remove_prefix(static_cast<size_t>(k_Part.ptr - begin) + 1);
    }
    return {};
}

auto Present(const Fs::path& file) -> bool
{
    std::error_code ec;
    return file.is_absolute() && Fs::is_regular_file(file, ec);
}

auto MsvcRoot() -> Fs::path
{
    // vswhere also covers custom Visual Studio and Build Tools installations.
    const auto k_ProgramsEnv = TryEnvironmentValue("ProgramFiles(x86)");
    const Fs::path k_Programs = (k_ProgramsEnv && *k_ProgramsEnv) ? **k_ProgramsEnv : std::string{};
    const auto k_Where = k_Programs / "Microsoft Visual Studio/Installer/vswhere.exe";
    if (!Present(k_Where))
    {
        return {};
    }
    auto result = TryCaptureProcess({k_Where.string(), "-latest", "-products", "*", "-requires",
                                     "Microsoft.VisualStudio.Component.VC.Tools.x86.x64", "-property",
                                     "installationPath", "-utf8"},
                                    32768, false, 5000);
    if (!result || result->m_ExitCode || result->m_Truncated || result->m_Out.empty())
    {
        return {};
    }
    result->m_Out.erase(result->m_Out.find_last_not_of("\r\n") + 1);
    const Fs::path k_Root(std::u8string(result->m_Out.begin(), result->m_Out.end()));
    if (!k_Root.is_absolute())
    {
        return {};
    }
    std::ifstream manifest(k_Root / "VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt");
    std::string version;
    if (!(manifest >> version) || ParseVersion(version) == Version{})
    {
        return {};
    }
    return k_Root / "VC/Tools/MSVC" / version;
}

auto Discover() -> WindowsSdk
{
    WindowsSdk sdk;
    const auto k_Tools = MsvcRoot();
    if (Present(k_Tools / "lib/x64/libcmt.lib") && Present(k_Tools / "include/vcruntime.h"))
    {
        sdk.m_Libraries.push_back(k_Tools / "lib/x64");
        sdk.m_Includes.push_back(k_Tools / "include");
    }
    // Find the newest complete kit, comparing numeric components. Both library
    // families and the headers must come from the same kit.
    std::array<wchar_t, 32768> buffer{};
    DWORD bytes = sizeof(buffer);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots", L"KitsRoot10",
                     RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, buffer.data(), &bytes) != ERROR_SUCCESS)
    {
        return sdk;
    }
    const Fs::path k_Root(buffer.data());
    if (!k_Root.is_absolute())
    {
        return sdk;
    }
    Version best{};
    Fs::path selected;
    std::error_code ec;
    for (Fs::directory_iterator it(k_Root / "Lib", ec), end; !ec && it != end; it.increment(ec))
    {
        const auto k_Name = it->path().filename();
        const auto k_Version = ParseVersion(k_Name.string());
        const auto k_Headers = k_Root / "Include" / k_Name;
        if (k_Version > best && Present(it->path() / "um/x64/kernel32.lib") &&
            Present(it->path() / "um/x64/synchronization.lib") && Present(it->path() / "um/x64/advapi32.lib") &&
            Present(it->path() / "ucrt/x64/libucrt.lib") && Present(k_Headers / "um/windows.h") &&
            Present(k_Headers / "ucrt/stdio.h"))
        {
            best = k_Version;
            selected = k_Name;
        }
    }
    if (!selected.empty())
    {
        for (const auto* dir : {"ucrt/x64", "um/x64"})
        {
            sdk.m_Libraries.push_back(k_Root / "Lib" / selected / dir);
        }
        for (const auto* dir : {"ucrt", "shared", "um", "winrt"})
        {
            sdk.m_Includes.push_back(k_Root / "Include" / selected / dir);
        }
    }
    return sdk;
}

} // namespace

auto InstalledWindowsSdk() -> const WindowsSdk&
{
    static const WindowsSdk k_Sdk = Discover();
    return k_Sdk;
}
} // namespace Agni::NativeTools
