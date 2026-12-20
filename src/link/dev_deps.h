#ifndef AGNI_SRC_LINK_DEV_DEPS_H_
#define AGNI_SRC_LINK_DEV_DEPS_H_

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "base/Digest.hpp"
#include "cache/products.h"
#include "link/std_bundle.h"

namespace Agni {

// Phase 8B: `--dev-shared-deps` (`AGNI_DEV_SHARED_DEPS=1`) pre-linked dynamic
// dev dependencies.
constexpr std::uint64_t kDevDepsMaxBytes = std::uint64_t{256} << 20;  // 256 MiB

struct DevDepsVendorMember {
  std::string name;        // archive filename (sorted into key)
  std::string raw_digest;  // raw BLAKE3 hex digest of the archive bytes
  std::filesystem::path path;
};

struct DevDepsKeyInput {
  std::string triple;
  std::string arch;
  std::string debug_name;
  std::string linker_identity;
  std::string runtime_fp;
  std::string int128_fp;
  std::vector<std::string> system_links;
  std::vector<StdBundleMember> std_members;
  std::vector<DevDepsVendorMember> vendor_members;
  bool include_runtime = false;
};

struct DevDepsMeta {
  FileDigest dll{};
  FileDigest implib{};  // Windows only; size==0 on Linux
};

Digest DevDepsKey(const Digest& secret, const DevDepsKeyInput& input);
std::string FormatDevDepsMeta(const Digest& secret, const DevDepsMeta& meta);
std::optional<DevDepsMeta> ParseDevDepsMeta(const Digest& secret,
                                            std::string_view bytes);

struct DevDepsResult {
  std::filesystem::path
      runtime_lib;  // `<cache_root>/dev-deps/dev-deps-<key32>.dll` or `.so`
  std::filesystem::path
      link_input;  // `.lib` import library on Windows, `.so` on Linux
  FileDigest runtime_digest{};  // verified keyed FileDigest of `runtime_lib`
  bool cache_hit = false;
  bool includes_runtime = false;
};

// Reuses a MAC-verified cached dynamic dependency library from
// `<cache_root>/dev-deps/`, or links and publishes it atomically on a miss.
// Returns nullopt on any failure (caller falls back cleanly to static linking).
std::optional<DevDepsResult> PrepareDevDeps(
    const Digest& secret, const DevDepsKeyInput& input,
    const std::vector<std::string>& export_symbols,
    const std::filesystem::path& runtime_obj,
    const std::filesystem::path& int128_archive,
    const std::vector<std::string>& system_link_args,
    const std::filesystem::path& cache_root,
    const std::filesystem::path& staging_dir, StatIndex* stat_index,
    bool windows_os, std::size_t link_threads, bool* spawned_linker = nullptr);

// Phase 8B: Windows dynamic-CRT linker overrides used symmetrically for BOTH
// `dev-deps-*.dll` and the `--dev-shared-deps` EXE when the captured link line
// defaults to static `libcmt`, so EXE and DLL always share a single
// process-wide dynamic UCRT heap and stdio table.
std::vector<std::string> WindowsDevDepsDynamicCrtArgs();

}  // namespace Agni

#endif  // AGNI_SRC_LINK_DEV_DEPS_H_
