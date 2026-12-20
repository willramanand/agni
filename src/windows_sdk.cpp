#include "native_tools.hpp"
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

namespace Agni::native_tools {
namespace {

using Version = std::array<unsigned, 4>;

Version parse_version(std::string_view name) {
    Version result{};
    for (size_t i = 0; i != result.size(); ++i) {
        const auto* begin = name.data();
        const auto* end = begin + name.size();
        const auto part = std::from_chars(begin, end, result[i]);
        if (part.ec != std::errc()) {
            return {};
        }
        if (part.ptr == end) {
            return result;
        }
        if (*part.ptr != '.') {
            return {};
        }
        name.remove_prefix(static_cast<size_t>(part.ptr - begin) + 1);
    }
    return {};
}

bool present(const fs::path& file) {
    std::error_code ec;
    return file.is_absolute() && fs::is_regular_file(file, ec);
}

fs::path msvc_root() {
    // vswhere also covers custom Visual Studio and Build Tools installations.
    const auto programs_env = TryEnvironmentValue("ProgramFiles(x86)");
    const fs::path programs =
        (programs_env && *programs_env) ? **programs_env : std::string{};
    const auto where = programs / "Microsoft Visual Studio/Installer/vswhere.exe";
    if (!present(where)) {
        return {};
    }
    auto result = TryCaptureProcess({where.string(), "-latest", "-products", "*", "-requires",
                                     "Microsoft.VisualStudio.Component.VC.Tools.x86.x64",
                                     "-property", "installationPath", "-utf8"},
                                    32768, false, 5000);
    if (!result || result->m_ExitCode || result->m_Truncated || result->m_Out.empty()) {
        return {};
    }
    result->m_Out.erase(result->m_Out.find_last_not_of("\r\n") + 1);
    const fs::path root(std::u8string(result->m_Out.begin(), result->m_Out.end()));
    if (!root.is_absolute()) {
        return {};
    }
    std::ifstream manifest(root / "VC/Auxiliary/Build/Microsoft.VCToolsVersion.default.txt");
    std::string version;
    if (!(manifest >> version) || parse_version(version) == Version{}) {
        return {};
    }
    return root / "VC/Tools/MSVC" / version;
}

WindowsSdk discover() {
    WindowsSdk sdk;
    const auto tools = msvc_root();
    if (present(tools / "lib/x64/libcmt.lib") && present(tools / "include/vcruntime.h")) {
        sdk.libraries.push_back(tools / "lib/x64");
        sdk.includes.push_back(tools / "include");
    }
    // Find the newest complete kit, comparing numeric components. Both library
    // families and the headers must come from the same kit.
    std::array<wchar_t, 32768> buffer{};
    DWORD bytes = sizeof(buffer);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows Kits\\Installed Roots",
                     L"KitsRoot10", RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, buffer.data(),
                     &bytes) != ERROR_SUCCESS) {
        return sdk;
    }
    const fs::path root(buffer.data());
    if (!root.is_absolute()) {
        return sdk;
    }
    Version best{};
    fs::path selected;
    std::error_code ec;
    for (fs::directory_iterator it(root / "Lib", ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename();
        const auto version = parse_version(name.string());
        const auto headers = root / "Include" / name;
        if (version > best && present(it->path() / "um/x64/kernel32.lib") &&
            present(it->path() / "um/x64/synchronization.lib") &&
            present(it->path() / "um/x64/advapi32.lib") &&
            present(it->path() / "ucrt/x64/libucrt.lib") && present(headers / "um/windows.h") &&
            present(headers / "ucrt/stdio.h")) {
            best = version;
            selected = name;
        }
    }
    if (!selected.empty()) {
        for (const auto* dir : {"ucrt/x64", "um/x64"}) {
            sdk.libraries.push_back(root / "Lib" / selected / dir);
        }
        for (const auto* dir : {"ucrt", "shared", "um", "winrt"}) {
            sdk.includes.push_back(root / "Include" / selected / dir);
        }
    }
    return sdk;
}

} // namespace

const WindowsSdk& installed_windows_sdk() {
    static const WindowsSdk sdk = discover();
    return sdk;
}
} // namespace Agni::native_tools
