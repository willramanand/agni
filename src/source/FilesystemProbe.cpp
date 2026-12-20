#include "source/FilesystemProbe.hpp"

#include <algorithm>
#include <climits>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "base/Hash.hpp"
#include "source/InputProbe.hpp"

#ifdef _WIN32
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
#ifdef _WIN32
// Losslessly encodes Windows UTF-16 code units (including unpaired surrogates)
// as WTF-8: identical to UTF-8 for valid Unicode and distinct for lone
// surrogates, so hashing/diagnostics never collide or abort.
auto EncodeWtf8(std::wstring_view native) -> std::string
{
    std::string out;
    out.reserve(native.size());
    for (size_t i = 0; i < native.size(); ++i)
    {
        const uint32_t k_Unit = static_cast<uint16_t>(native[i]);
        if (k_Unit < 0x80U)
        {
            out.push_back(static_cast<char>(k_Unit));
        }
        else if (k_Unit < 0x800U)
        {
            out.push_back(static_cast<char>(0xC0U | (k_Unit >> 6U)));
            out.push_back(static_cast<char>(0x80U | (k_Unit & 0x3FU)));
        }
        else if (k_Unit >= 0xD800U && k_Unit <= 0xDBFFU && i + 1 < native.size())
        {
            const uint32_t k_Low = static_cast<uint16_t>(native[i + 1]);
            if (k_Low >= 0xDC00U && k_Low <= 0xDFFFU)
            {
                const uint32_t k_Cp = 0x10000U + (((k_Unit - 0xD800U) << 10U) | (k_Low - 0xDC00U));
                out.push_back(static_cast<char>(0xF0U | (k_Cp >> 18U)));
                out.push_back(static_cast<char>(0x80U | ((k_Cp >> 12U) & 0x3FU)));
                out.push_back(static_cast<char>(0x80U | ((k_Cp >> 6U) & 0x3FU)));
                out.push_back(static_cast<char>(0x80U | (k_Cp & 0x3FU)));
                ++i;
            }
            else
            {
                out.push_back(static_cast<char>(0xE0U | (k_Unit >> 12U)));
                out.push_back(static_cast<char>(0x80U | ((k_Unit >> 6U) & 0x3FU)));
                out.push_back(static_cast<char>(0x80U | (k_Unit & 0x3FU)));
            }
        }
        else
        {
            out.push_back(static_cast<char>(0xE0U | (k_Unit >> 12U)));
            out.push_back(static_cast<char>(0x80U | ((k_Unit >> 6U) & 0x3FU)));
            out.push_back(static_cast<char>(0x80U | (k_Unit & 0x3FU)));
        }
    }
    return out;
}
#endif

auto NativePathBytes(const Fs::path& path) -> std::string
{
#ifdef _WIN32
    return EncodeWtf8(path.native());
#else
    return path.native();
#endif
}

auto TryProbePathBytes(const Fs::path& path) -> std::optional<std::string>
{
#ifdef _WIN32
    const auto& native = path.native();
    if (native.empty())
    {
        return std::string{};
    }
    if (native.size() > static_cast<size_t>(INT_MAX))
    {
        return std::nullopt;
    }
    const int k_SrcLen = static_cast<int>(native.size());
    const int k_Needed =
        WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, native.data(), k_SrcLen, nullptr, 0, nullptr, nullptr);
    if (k_Needed <= 0)
    {
        return std::nullopt;
    }
    std::string out(static_cast<size_t>(k_Needed), '\0');
    const int k_Written = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, native.data(), k_SrcLen, out.data(),
                                              k_Needed, nullptr, nullptr);
    if (k_Written != k_Needed)
    {
        return std::nullopt;
    }
    return out;
#else
    return std::string(path.native());
#endif
}

auto TryDecodeProbePath(std::string_view bytes) -> std::optional<Fs::path>
{
    if (bytes.empty())
    {
        return Fs::path{};
    }
#ifdef _WIN32
    if (bytes.size() > static_cast<size_t>(INT_MAX))
    {
        return std::nullopt;
    }
    const int k_Needed =
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), static_cast<int>(bytes.size()), nullptr, 0);
    if (k_Needed <= 0)
    {
        return std::nullopt;
    }
    std::wstring wide(static_cast<size_t>(k_Needed), L'\0');
    const int k_Written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                              static_cast<int>(bytes.size()), wide.data(), k_Needed);
    if (k_Written != k_Needed)
    {
        return std::nullopt;
    }
    return Fs::path(std::move(wide));
#else
    return Fs::path(std::string(bytes));
#endif
}
} // namespace

auto ProbePathBytes(const Fs::path& path) -> std::string
{
    return NativePathBytes(path);
}
auto DirectoryListingProbe(const Fs::path& dir) -> std::string
{
    std::error_code ec;
    Fs::directory_iterator it(dir, ec);
    if (ec)
    {
        return "!";
    }
    std::vector<std::string> items;
    for (; it != Fs::directory_iterator(); it.increment(ec))
    {
        if (ec)
        {
            return "!";
        }
        std::error_code stEc;
        const auto k_St = it->symlink_status(stEc);
        char tag = 'o';
        if (!stEc)
        {
            if (Fs::is_symlink(k_St))
            {
                tag = 's';
            }
            else if (Fs::is_directory(k_St))
            {
                tag = 'd';
            }
            else if (Fs::is_regular_file(k_St))
            {
                tag = 'f';
            }
        }
        std::string key = NativePathBytes(it->path().filename());
        key.push_back('\0');
        key.push_back(tag);
        items.push_back(std::move(key));
    }
    if (ec)
    {
        return "!";
    }
    if (items.empty())
    {
        return "!empty";
    }
    std::sort(items.begin(), items.end());
    Hasher hasher;
    for (const auto& item : items)
    {
        hasher.UpdateField(item);
    }
    return hasher.GetHexDigest();
}
namespace
{
auto PathExactCase(const Fs::path& path) -> bool
{
    const auto k_Fname = path.filename();
    if (k_Fname.empty() || k_Fname == "." || k_Fname == "..")
    {
        return true;
    }
#ifdef _WIN32
    const auto& native = k_Fname.native();
    if (native.find_first_of(L"*?") == std::wstring::npos)
    {
        WIN32_FIND_DATAW data{};
        const HANDLE k_Handle = FindFirstFileW(path.c_str(), &data);
        if (k_Handle != INVALID_HANDLE_VALUE)
        {
            FindClose(k_Handle);
            return std::wstring_view(data.cFileName) == native;
        }
        const DWORD k_Err = GetLastError();
        if (k_Err == ERROR_FILE_NOT_FOUND || k_Err == ERROR_PATH_NOT_FOUND)
        {
            return false;
        }
        return true;
    }
#endif
    const auto k_Parent = path.parent_path();
    if (k_Parent.empty())
    {
        return true;
    }
    std::error_code dirErr;
    Fs::directory_iterator it(k_Parent, dirErr);
    for (const Fs::directory_iterator k_End; !dirErr && it != k_End; it.increment(dirErr))
    {
        if (it->path().filename() == k_Fname)
        {
            return true;
        }
    }
    return static_cast<bool>(dirErr);
}
} // namespace

auto EvaluateProbe(const InputProbe& probe) -> std::string
{
    // A path the host cannot represent returns "#" (never equal to a recorded
    // result: "0", "1", "!" or an absolute path).
    const auto k_Path = TryDecodeProbePath(probe.m_Path);
    if (!k_Path)
    {
        return "#";
    }
    std::error_code error;
    const auto k_Flag = [&](bool value)
    {
        return error ? std::string("!") : value ? "1" : "0";
    };
    switch (probe.m_Kind)
    {
    case InputProbe::Kind::Exists:
    {
        const bool k_Value = Fs::exists(*k_Path, error);
        if (error)
        {
            return "!";
        }
        return k_Flag(k_Value && PathExactCase(*k_Path));
    }
    case InputProbe::Kind::Regular:
    {
        const bool k_Value = Fs::is_regular_file(*k_Path, error);
        return k_Flag(k_Value);
    }
    case InputProbe::Kind::Directory:
    {
        const bool k_Value = Fs::is_directory(*k_Path, error);
        return k_Flag(k_Value);
    }
    case InputProbe::Kind::Canonical:
    {
        const auto k_Value = Fs::canonical(*k_Path, error);
        if (error)
        {
            return "!";
        }
        auto bytes = TryProbePathBytes(k_Value);
        return bytes ? std::move(*bytes) : "#";
    }
    case InputProbe::Kind::WeaklyCanonical:
    {
        const auto k_Value = Fs::weakly_canonical(*k_Path, error);
        if (error)
        {
            return "!";
        }
        auto bytes = TryProbePathBytes(k_Value);
        return bytes ? std::move(*bytes) : "#";
    }
    case InputProbe::Kind::Equivalent:
    {
        const auto k_Other = TryDecodeProbePath(probe.m_Other);
        if (!k_Other)
        {
            return "#";
        }
        const bool k_Value = Fs::equivalent(*k_Path, *k_Other, error);
        return k_Flag(k_Value);
    }
    case InputProbe::Kind::DirListing:
    {
        return DirectoryListingProbe(*k_Path);
    }
    }
    return "!";
}

} // namespace Agni
