#ifndef AGNI_SRC_FFI_BIND_C_CACHE_HPP_
#define AGNI_SRC_FFI_BIND_C_CACHE_HPP_

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "ffi/bind_c/Options.hpp"
#include "ffi/bind_c/Manifest.hpp"

namespace Agni::BindC
{

// D795: `<dir>/../lib/clang/<v>/include` (Windows bin/libclang.dll) or
// `<dir>/clang/<v>/include` (lib/libclang.so) holding stddef.h; the highest
// version wins. Path arithmetic only.
auto ClangBuiltinInclude(bool allowFallbackClang = false, std::string_view explicitClang = {})
    -> std::optional<fs::path>;

// rf1-c nit: the libclang identity in the cache key = BLAKE3 of its bytes
// (streamed), memoized by (size, mtime).
auto LibclangDigest() -> std::string;

// R6a.9c cache key: content only, length-prefixed fields.
auto CacheKey(const Options& options, const std::vector<fs::path>& roots, const std::vector<ManifestInput>& inputs)
    -> std::string;

// CI.1 (D-CI1-2): the options alone (no libclang, no header bytes).
auto OptionsDigest(const Options& options) -> std::string;

// Whether `old` (an untrusted manifest) still describes `out`.
auto UpToDate(const Manifest& old, const Options& options, const std::vector<fs::path>& roots, const fs::path& out)
    -> bool;

// The skip report: every declaration not bound, with its reason (E0606 for
// macros).
void ReportSkips(const std::vector<ManifestSkip>& skips);

} // namespace Agni::BindC

#endif // AGNI_SRC_FFI_BIND_C_CACHE_HPP_
