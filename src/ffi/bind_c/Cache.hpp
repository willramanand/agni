#ifndef AGNI_SRC_FFI_BIND_C_CACHE_HPP_
#define AGNI_SRC_FFI_BIND_C_CACHE_HPP_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ffi/bind_c/Options.hpp"
#include "ffi/bind_c/Manifest.hpp"

namespace Agni::bind_c {

// D795: `<dir>/../lib/clang/<v>/include` (Windows bin/libclang.dll) or
// `<dir>/clang/<v>/include` (lib/libclang.so) holding stddef.h; the highest
// version wins. Path arithmetic only.
std::optional<fs::path> ClangBuiltinInclude(
    bool allow_fallback_clang = false, std::string_view explicit_clang = {});

// rf1-c nit: the libclang identity in the cache key = BLAKE3 of its bytes
// (streamed), memoized by (size, mtime).
std::string LibclangDigest();

// R6a.9c cache key: content only, length-prefixed fields.
std::string CacheKey(const Options& options, const std::vector<fs::path>& roots,
                     const std::vector<ManifestInput>& inputs);

// CI.1 (D-CI1-2): the options alone (no libclang, no header bytes).
std::string OptionsDigest(const Options& options);

// Whether `old` (an untrusted manifest) still describes `out`.
bool UpToDate(const Manifest& old, const Options& options,
              const std::vector<fs::path>& roots, const fs::path& out);

// The skip report: every declaration not bound, with its reason (E0606 for
// macros).
void ReportSkips(const std::vector<ManifestSkip>& skips);

}  // namespace Agni::bind_c

#endif  // AGNI_SRC_FFI_BIND_C_CACHE_HPP_
