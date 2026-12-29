#include "cli/CompilerInputs.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <expected>
#include <filesystem>
#include <fstream>
#include <ios>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "package/Error.hpp"
#include "package/PackageGraph.hpp"
#include "package/SourceWalk.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "support/ToolName.hpp"

namespace Agni::Cli
{
namespace Fs = std::filesystem;

PlanFile::PlanFile(Fs::path directory, Fs::path path) : m_Directory(std::move(directory)), m_Path(std::move(path))
{
}

PlanFile::PlanFile(PlanFile&& other) noexcept
    : m_Directory(std::exchange(other.m_Directory, {})), m_Path(std::exchange(other.m_Path, {}))
{
}

auto PlanFile::operator=(PlanFile&& other) noexcept -> PlanFile&
{
    if (this != &other)
    {
        std::error_code error;
        if (!m_Path.empty())
        {
            Fs::remove(m_Path, error);
        }
        if (!m_Directory.empty())
        {
            Fs::remove(m_Directory, error);
        }
        m_Directory = std::exchange(other.m_Directory, {});
        m_Path = std::exchange(other.m_Path, {});
    }
    return *this;
}

auto PlanFile::Create(const std::string& data) -> std::expected<PlanFile, Project::Error>
{
    std::error_code ec;
    const auto k_TempRoot = Fs::temp_directory_path(ec);
    if (ec || k_TempRoot.empty())
    {
        return std::unexpected(Project::Error("PKG0002", "cannot create an isolated compiler input file"));
    }
    std::random_device random;
    for (std::size_t attempt = 0; attempt < 16; ++attempt)
    {
        const auto k_Directory = k_TempRoot / (std::string(Agni::k_ToolName) + "-inputs-" + std::to_string(random()) +
                                               '-' + std::to_string(random()));
        if (Fs::create_directory(k_Directory, ec) && !ec)
        {
            const auto k_Path = k_Directory / "inputs.toml";
            if (const auto k_Written = Agni::TryWriteWholeFile(k_Path, data); !k_Written)
            {
                std::error_code rmEc;
                Fs::remove(k_Path, rmEc);
                Fs::remove(k_Directory, rmEc);
                return std::unexpected(Project::Error("PKG0002", k_Written.error()));
            }
            return PlanFile(k_Directory, k_Path);
        }
        ec.clear();
    }
    return std::unexpected(Project::Error("PKG0002", "cannot create an isolated compiler input file"));
}
PlanFile::~PlanFile()
{
    std::error_code error;
    if (!m_Path.empty())
    {
        Fs::remove(m_Path, error);
    }
    if (!m_Directory.empty())
    {
        Fs::remove(m_Directory, error);
    }
}

// L3: every module of the package's source root but the entry, as the logical
// names the entry can import (`dir.file`), sorted. A file whose path is no
// identifier chain is no module.
auto WriteGeneratedFileIfChanged(const Fs::path& destination, std::string_view content)
    -> std::expected<bool, Project::Error>
{
    std::error_code ec;
    if (Fs::is_regular_file(destination, ec))
    {
        const auto k_Existing = Agni::ReadBounded(destination, size_t{64} * 1024 * 1024);
        if (k_Existing.m_Status == Agni::BoundedRead::Status::Ok && k_Existing.m_Text == content)
        {
            return false;
        }
    }
    if (!destination.parent_path().empty())
    {
        Fs::create_directories(destination.parent_path(), ec);
        if (ec)
        {
            return std::unexpected(Project::Error("PKG0002", "cannot write " + destination.string()));
        }
    }
    constexpr auto k_OpenMode = static_cast<std::ios::openmode>(static_cast<unsigned>(std::ios::binary) |
                                                                static_cast<unsigned>(std::ios::trunc));
    std::ofstream out(destination, k_OpenMode);
    if (!out)
    {
        return std::unexpected(Project::Error("PKG0003", "cannot write " + destination.string()));
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out)
    {
        return std::unexpected(Project::Error("PKG0003", "failed writing " + destination.string()));
    }
    return true;
}

auto TestModuleNames(const Project::Package& package) -> std::expected<std::vector<std::string>, Project::Error>
{
    const auto k_Identifier = [](const std::string& part)
    {
        return !part.empty() && !std::isdigit(static_cast<unsigned char>(part[0])) &&
               std::all_of(part.begin(), part.end(),
                           [](char c)
                           {
                               return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
                           });
    };
    const auto k_Sources = Project::TryModuleSources(package);
    if (!k_Sources)
    {
        return std::unexpected(k_Sources.error());
    }
    std::vector<std::string> names;
    const auto k_Entry = package.m_Entry.lexically_normal();
    for (const auto& file : *k_Sources)
    {
        if (file == k_Entry)
        {
            continue;
        }
        auto relative = file.lexically_relative(package.m_SourceRoot.lexically_normal());
        relative.replace_extension();
        std::string name;
        bool valid = !relative.empty();
        for (const auto& part : relative)
        {
            valid = valid && k_Identifier(part.string());
            name += (name.empty() ? "" : ".") + part.string();
        }
        if (valid)
        {
            names.push_back(name);
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

auto ResolveBuildRoot(const Fs::path& root, const std::string& cliBuildDir,
                      const std::optional<Fs::path>& manifestBuildDir) -> Fs::path
{
    std::error_code ec;
    if (!cliBuildDir.empty())
    {
        const auto k_Abs = Fs::absolute(cliBuildDir, ec);
        return (ec ? Fs::path(cliBuildDir) : k_Abs).lexically_normal();
    }
    if (const auto k_EnvBuild = Agni::TryAgniEnv("BUILD_DIR"); k_EnvBuild && *k_EnvBuild && !(*k_EnvBuild)->empty())
    {
        const auto k_Abs = Fs::absolute(**k_EnvBuild, ec);
        return (ec ? Fs::path(**k_EnvBuild) : k_Abs).lexically_normal();
    }
    if (manifestBuildDir && !manifestBuildDir->empty())
    {
        return *manifestBuildDir;
    }
    return root / std::string(".agni") / "build";
}

} // namespace Agni::Cli
