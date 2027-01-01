#include "cache/Files.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

#include "platform/Files.hpp"

#ifdef _WIN32
#include <process.h>

#include <chrono>
#include <thread>
#else
#include <unistd.h>
#endif

namespace Agni
{

namespace Fs = std::filesystem;

namespace CacheInternal
{
auto AtomicWriteFile(const Fs::path& dir, const std::string& name, std::string_view label, const std::string& content)
    -> bool
{
    if (dir.empty())
    {
        return false;
    }
    std::error_code ec;
    const Fs::path k_Norm = dir.lexically_normal();
    if (!k_Norm.parent_path().empty())
    {
        if (!TryRequireNoLinks(k_Norm.parent_path(), k_Norm.filename(), std::string(label) + " directory"))
        {
            return false;
        }
    }
    if (!Fs::exists(k_Norm, ec))
    {
        Fs::create_directories(k_Norm, ec);
        if (ec)
        {
            return false;
        }
    }
    if (!TryRequireNoLinks(k_Norm, name, label))
    {
        return false;
    }
    const Fs::path k_Target = k_Norm / name;
    static std::atomic<uint64_t> writeSeq{0};
#ifdef _WIN32
    const unsigned long k_Pid = static_cast<unsigned long>(_getpid());
#else
    const unsigned long k_Pid = static_cast<unsigned long>(::getpid());
#endif
    const Fs::path k_Staged =
        k_Norm / ("." + name + ".tmp-" + std::to_string(k_Pid) + "-" + std::to_string(++writeSeq));
    if (!TryStageFile(k_Staged, content, k_Target))
    {
        return false;
    }
    for (int attempt = 0;; ++attempt)
    {
        Fs::rename(k_Staged, k_Target, ec);
        if (!ec)
        {
            return true;
        }
        if (attempt == 4)
        {
            break;
        }
#ifdef _WIN32
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
#else
        break;
#endif
    }
    if (!TryPublishFile(k_Staged, k_Target))
    {
        std::error_code ignored;
        Fs::remove(k_Staged, ignored);
        return false;
    }
    return true;
}

} // namespace CacheInternal

using CacheInternal::AtomicWriteFile;

auto WriteRegularCacheFile(const Fs::path& dir, std::string_view name, std::string_view label, std::string_view bytes)
    -> bool
{
    return AtomicWriteFile(dir, std::string(name), label, std::string(bytes));
}

auto ReadRegularCacheFile(const Fs::path& file, std::string_view label, size_t maxBytes) -> std::optional<std::string>
{
    if (file.empty())
    {
        return std::nullopt;
    }
    const Fs::path k_Norm = file.lexically_normal();
    Fs::path resolved = k_Norm;
    if (resolved.is_relative())
    {
        std::error_code ec;
        const Fs::path k_Cwd = Fs::current_path(ec);
        if (ec)
        {
            return std::nullopt;
        }
        resolved = (k_Cwd / resolved).lexically_normal();
    }
    const Fs::path k_Parent = resolved.parent_path();
    const Fs::path k_Name = resolved.filename();
    if (k_Parent.empty() || k_Name.empty() || k_Name == "." || k_Name == "..")
    {
        return std::nullopt;
    }
    if (!k_Parent.parent_path().empty() && !k_Parent.filename().empty())
    {
        if (!TryRequireNoLinks(k_Parent.parent_path(), k_Parent.filename() / k_Name, label))
        {
            return std::nullopt;
        }
    }
    else if (!TryRequireNoLinks(k_Parent, k_Name, label))
    {
        return std::nullopt;
    }
    const auto k_Read = ReadBounded(resolved, maxBytes);
    if (k_Read.m_Status != BoundedRead::Status::Ok)
    {
        return std::nullopt;
    }
    return k_Read.m_Text;
}

} // namespace Agni
