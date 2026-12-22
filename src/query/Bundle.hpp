#pragma once

#include <filesystem>
#include <optional>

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

[[nodiscard]]
auto LocateBundleDir() -> std::optional<std::filesystem::path>;

[[nodiscard]]
auto LoadAgentBundle(bool requireGuide, bool requireExamples, bool requireExplainLinks) -> BundleResult;

} // namespace Agni::Query
