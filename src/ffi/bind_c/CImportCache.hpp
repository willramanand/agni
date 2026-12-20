#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ffi/bind_c/Manifest.hpp"

namespace Agni::BindC
{

struct CImportRequestKeyInput
{
    std::string m_TargetTriple;
    std::string m_HeaderSpec;
    std::string m_CallerDir;
    std::string m_OptionsDigest;
    std::string m_RootsDigest;
    std::string m_OverlayDigest;
    std::string m_ToolchainDigest;
};

struct CImportCachePaths
{
    std::string m_RequestKey;
    std::filesystem::path m_CxPath;
    std::filesystem::path m_ManifestPath;
};

struct CImportCacheHit
{
    CImportCachePaths m_Paths;
    Manifest m_Manifest;
    std::string m_CxText;
};

// Computes deterministic 64-hex BLAKE3 request key from inputs known before
// parsing headers.
auto ComputeCImportRequestKey(const CImportRequestKeyInput& input) -> std::string;

// Returns `<cache_dir>/<target_profile>-<req_hash>.{cx,manifest.toml}`.
auto BuildCImportCachePaths(const std::filesystem::path& cacheDir, std::string_view targetProfile,
                            const CImportRequestKeyInput& input) -> CImportCachePaths;

// Verifies cached `.manifest.toml` (generator version, target, request key,
// options digest, confined transitive `[[input]]` `text_digest()` checks) and
// `.agni` `output` `text_digest()`. Returns nullopt on any miss or mismatch so
// the caller re-translates without trusting stale cache.
auto ProbeCImportCache(const CImportCachePaths& paths, const CImportRequestKeyInput& input,
                       std::string_view targetProfile, std::string_view expectedModule,
                       const std::vector<std::filesystem::path>& roots) -> std::optional<CImportCacheHit>;

} // namespace Agni::BindC
