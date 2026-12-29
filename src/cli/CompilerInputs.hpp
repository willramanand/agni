#pragma once

#include <expected>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"

namespace Agni::Project
{
struct Package;
} // namespace Agni::Project

namespace Agni::Cli
{
// Own one isolated command input until the compiler has consumed it.
class PlanFile
{
public:
    [[nodiscard]]
    static auto Create(const std::string& data) -> std::expected<PlanFile, Project::Error>;
    PlanFile(const PlanFile&) = delete;
    auto operator=(const PlanFile&) -> PlanFile& = delete;
    PlanFile(PlanFile&& other) noexcept;
    auto operator=(PlanFile&& other) noexcept -> PlanFile&;
    ~PlanFile();

    [[nodiscard]]
    auto Path() const -> const std::filesystem::path&
    {
        return m_Path;
    }

private:
    PlanFile(std::filesystem::path directory, std::filesystem::path path);

    std::filesystem::path m_Directory;
    std::filesystem::path m_Path;
};

// Preserve mtimes of unchanged generated C bindings and test bundles.
[[nodiscard]]
auto WriteGeneratedFileIfChanged(const std::filesystem::path& destination, std::string_view content)
    -> std::expected<bool, Project::Error>;

[[nodiscard]]
auto TestModuleNames(const Project::Package& package) -> std::expected<std::vector<std::string>, Project::Error>;

auto ResolveBuildRoot(const std::filesystem::path& root, const std::string& cliBuildDir,
                      const std::optional<std::filesystem::path>& manifestBuildDir) -> std::filesystem::path;
} // namespace Agni::Cli
