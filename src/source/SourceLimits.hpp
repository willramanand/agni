#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace Agni
{

// Parser recovery reports at most this many diagnostics per file, then stops
// with E0002: a UX cutoff like clang's -ferror-limit, not a capacity bound.
// `--error-limit N` (0 = unlimited) on Agni sets it once for the request before
// parsing.
constexpr size_t k_DefaultErrorLimit = 32;
void SetErrorLimit(size_t limit);
auto ErrorLimit() -> size_t;
// Borrow-check work budget multiplier (D53): each function body may spend
// scale x max(F, k x body source bytes) analysis units, then stops with E0002;
// 0 = unlimited. The `--borrow-work-scale N` flag sets this multiplier once,
// before checking starts; it joins the no-op input-manifest context.
constexpr size_t k_DefaultBorrowWorkScale = 1;
void SetBorrowWorkScale(size_t scale);
auto BorrowWorkScale() -> size_t;
// The E0002 note that ends a file's diagnostics at `limit` (parser and semantic
// recovery).
auto ErrorLimitNote(size_t limit) -> std::string;

// Per-file source bound (entry file, every imported module, `agni fmt` input
// and output). Not a size policy - a program may hold any number of files - but
// a representation limit: runtime panics and allocation traces pass a source
// line and column as i32 (`agni_panic`), and both are at most the file's byte
// count + 1 (Source::position, end-of-file spans included), so a file of at
// most INT32_MAX - 1 bytes always fits.
constexpr size_t k_SourceSizeRepresentationLimit = size_t{INT32_MAX} - 1;
// The per-file bound in effect: source_size_representation_limit, unless the
// test-only AGNI_INTERNAL_SOURCE_LIMIT (decimal bytes) lowers it, so boundary
// tests need no 2 GiB files. The override can never raise the bound.
auto SourceSizeLimit() -> size_t;
// "the per-file source limit of N bytes", for diagnostics.
auto SourceSizeLimitText() -> std::string;
// L4 (D-C231): bound on one `@build::embed` file. No policy cap
// (no-arbitrary-limits): the file is held in memory and emitted as one
// constant, so the bound is a representation one, 4 GiB - 1 bytes. The
// test-only AGNI_INTERNAL_EMBED_LIMIT (decimal bytes) lowers it, never raises
// it.
constexpr size_t k_EmbedSizeRepresentationLimit = size_t{UINT32_MAX};
auto EmbedSizeLimit() -> size_t;
// Bound on one `@build::embed_dir` directory: 64 MiB total bytes and 4096 files
// by default, lowered (never raised) by test-only AGNI_INTERNAL_EMBED_DIR_LIMIT
// / AGNI_INTERNAL_EMBED_DIR_MAX_FILES.
constexpr size_t k_EmbedDirSizeCeiling = size_t{64} * 1024 * 1024;
auto EmbedDirSizeLimit() -> size_t;
constexpr size_t k_EmbedDirFileCeiling = 4096;
auto EmbedDirFileLimit() -> size_t;

} // namespace Agni
