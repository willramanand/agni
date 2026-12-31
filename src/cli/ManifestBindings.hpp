#pragma once

#include <expected>
#include <filesystem>
#include <set>
#include <span>
#include <string>

#include "package/Error.hpp"

namespace Agni
{
struct TargetDescription;
namespace Project
{
struct CImport;
struct Package;
} // namespace Project
} // namespace Agni

namespace Agni::Cli
{
// Project bindings report progress on stderr so stdout remains available
// for the requested project report.
auto RunProjectBinding(std::span<std::string> arguments) -> int;

struct ManifestBindings
{
    const Project::Package& m_Package;
    const TargetDescription& m_Target;
    const std::set<std::string>& m_ExtraKnownNames;
    std::filesystem::path m_Sysroot{};

    [[nodiscard]]
    auto Generate(bool locked, bool vendor, std::span<const Project::CImport> extra) const
        -> std::expected<void, Project::Error>;
    [[nodiscard]]
    auto CheckLock() const -> std::expected<void, Project::Error>;
};
} // namespace Agni::Cli
