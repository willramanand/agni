#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#include "protocol/Json.hpp"
#include "query/QueryTypes.hpp"

namespace Agni::Query
{

struct LoadedBundle
{
    std::filesystem::path m_Root;
    Protocol::Json m_Manifest;
    Protocol::Json m_Guide;
    Protocol::Json m_Examples;
    Protocol::Json m_ExplainLinks;
};

struct BundleResult
{
    std::optional<LoadedBundle> m_Bundle;
    std::optional<QueryError> m_Error;
};

struct StdIndexBundleResult
{
    std::optional<std::string> m_StdIndexText;
    std::optional<Protocol::Json> m_StdCoverage;
    std::optional<QueryError> m_Error;
    bool m_NotInManifest = false;
};

[[nodiscard]]
auto LocateBundleDir() -> std::optional<std::filesystem::path>;

[[nodiscard]]
auto LoadAgentBundle(bool requireGuide, bool requireExamples, bool requireExplainLinks) -> BundleResult;

[[nodiscard]]
auto LoadAgentStdIndex(std::string_view targetName = {}, bool loadCoverage = false) -> StdIndexBundleResult;

} // namespace Agni::Query
