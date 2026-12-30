#pragma once

#include <filesystem>
#include <optional>
#include <string>

#include "model/LanguageMode.hpp"
#include "query/SymbolModel.hpp"

namespace Agni
{
struct Program;
struct TargetDescription;
} // namespace Agni

namespace Agni::Query
{

struct ExtractOptions
{
    std::string m_PackageName = "std";
    std::filesystem::path m_PackageRoot;
    std::string m_TargetName;
    LanguageMode m_LanguageMode = LanguageMode::Beta2026;
    bool m_StdMode = true;
    bool m_SignatureContractsOnly = false;
};

[[nodiscard]]
auto LocateStdlibRoot() -> std::optional<std::filesystem::path>;
[[nodiscard]]
auto ExtractProgramSymbols(const Program& program, const ExtractOptions& opts) -> SymbolIndex;
[[nodiscard]]
auto BuildStdlibIndex(const TargetDescription& target, LanguageMode mode, const std::filesystem::path& stdRoot,
                      SymbolIndex& outIndex, std::string& outError) -> bool;
[[nodiscard]]
auto ExtractSourceFileSymbols(const std::filesystem::path& filePath, const TargetDescription& target, LanguageMode mode,
                              SymbolIndex& outIndex, std::string& outError) -> bool;

} // namespace Agni::Query
