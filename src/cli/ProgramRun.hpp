#pragma once

#include <cstddef>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "package/Error.hpp"

namespace Agni
{
struct TargetDescription;
}
namespace Agni::Cli
{
struct CompileResult;

// Cap buffered user output even for a program that prints continuously.
// Compiler output is captured in full.
inline constexpr std::size_t k_ProgramOutputLimit = std::size_t{4} * 1024 * 1024;

struct ProgramRun
{
    std::string_view m_Command;
    bool m_Json;
    const std::filesystem::path& m_Destination;
    const std::vector<std::string>& m_Arguments;
    const std::filesystem::path& m_Root;
    const std::string& m_FuzzDirectory;
    const TargetDescription* m_Target = nullptr;
    std::string_view m_TargetSdk;
    std::string_view m_Runner;

    [[nodiscard]]
    auto Execute(CompileResult& out) const -> std::expected<int, Project::Error>;
};
} // namespace Agni::Cli
