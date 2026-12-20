#include "source/ShippedStd.hpp"

#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#include "config.hpp"
#include "native_tools.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"

namespace Agni
{

namespace Fs = std::filesystem;

auto native_tools::development() -> bool
{
    static const bool k_Located = []
    {
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return false;
        }
        const auto k_Dir = k_Exe->parent_path();
        if (!k_Dir.is_absolute())
        {
            return false;
        }
        // Match the actual build directory, including a multi-config generator's
        // configuration subdirectory. A copied binary must use its own
        // installation.
        const Fs::path k_Build{AGNI_DEVELOPMENT_BINARY_DIR};
        std::error_code ec;
        bool development = k_Build.is_absolute() && Fs::equivalent(k_Dir, k_Build, ec);
        std::string_view configs = AGNI_DEVELOPMENT_CONFIGS;
        while (!development && !configs.empty() && k_Build.is_absolute())
        {
            const auto k_Sep = configs.find(';');
            const auto k_Config = configs.substr(0, k_Sep);
            if (!k_Config.empty() && k_Config == k_Dir.filename().string())
            {
                development = Fs::equivalent(k_Dir.parent_path(), k_Build, ec);
            }
            if (k_Sep == std::string_view::npos)
            {
                break;
            }
            configs.remove_prefix(k_Sep + 1);
        }
        return development;
    }();
    return k_Located;
}

auto ShippedStdRoot() -> const std::filesystem::path&
{
    namespace Fs = std::filesystem;
    static const Fs::path k_Root = []() -> Fs::path
    {
        const auto k_Exe = TryExecutablePath();
        if (!k_Exe)
        {
            return {};
        }
        const auto k_Dir = k_Exe->parent_path();
        if (!k_Dir.is_absolute())
        {
            return {};
        }

        const bool k_Development = native_tools::development();
        std::error_code ec;
        const Fs::path k_Candidate =
            k_Development ? Fs::path(CRUX_STDLIB_DIR) : k_Dir.parent_path() / "share" / "agni" / "stdlib";
        if (!k_Candidate.is_absolute())
        {
            return {};
        }
        auto canonical = Fs::canonical(k_Candidate, ec);
        if (ec || !Fs::is_directory(canonical / "std", ec))
        {
            return {};
        }
        return canonical;
    }();
    return k_Root;
}

auto ShippedStdText(std::string_view relative) -> std::string
{
    const auto& root = ShippedStdRoot();
    if (root.empty())
    {
        return {};
    }
    const auto k_Read = ReadBounded(root / std::filesystem::path(relative), 1U << 20U);
    return k_Read.m_Status == BoundedRead::Status::Ok ? k_Read.m_Text : std::string{};
}

} // namespace Agni
