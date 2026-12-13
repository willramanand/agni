#pragma once

#include "bind_c/manifest.hpp"

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace crux::bind_c {

struct CImportRequestKeyInput {
    std::string target_triple;
    std::string header_spec;
    std::string caller_dir;
    std::string options_digest;
    std::string roots_digest;
    std::string overlay_digest;
    std::string toolchain_digest;
};

struct CImportCachePaths {
    std::string request_key;
    std::filesystem::path cx_path;
    std::filesystem::path manifest_path;
};

struct CImportCacheHit {
    CImportCachePaths paths;
    Manifest manifest;
    std::string cx_text;
};

// Computes deterministic 64-hex BLAKE3 request key from inputs known before parsing headers.
std::string compute_c_import_request_key(const CImportRequestKeyInput& input);

// Returns `<cache_dir>/<target_profile>-<req_hash>.{cx,manifest.toml}`.
CImportCachePaths c_import_cache_paths(const std::filesystem::path& cache_dir,
                                       std::string_view target_profile,
                                       const CImportRequestKeyInput& input);

// Verifies cached `.manifest.toml` (generator version, target, request key, options digest,
// confined transitive `[[input]]` `text_digest()` checks) and `.cx` `output` `text_digest()`.
// Returns nullopt on any miss or mismatch so the caller re-translates without trusting stale cache.
std::optional<CImportCacheHit> probe_c_import_cache(const CImportCachePaths& paths,
                                                    const CImportRequestKeyInput& input,
                                                    std::string_view target_profile,
                                                    std::string_view expected_module,
                                                    const std::vector<std::filesystem::path>& roots);

} // namespace crux::bind_c
