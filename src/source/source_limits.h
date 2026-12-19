#ifndef AGNI_SRC_SOURCE_SOURCE_LIMITS_H_
#define AGNI_SRC_SOURCE_SOURCE_LIMITS_H_

#include <cstddef>
#include <cstdint>
#include <string>

namespace crux {

// `ceiling`, or a lower decimal count from the test-only variable `name`;
// garbage, empty or larger values leave `ceiling`, so the override can only
// tighten a bound.
size_t internal_lowered_limit(const char* name, size_t ceiling);
// Parser recovery reports at most this many diagnostics per file, then stops
// with E0002: a UX cutoff like clang's -ferror-limit, not a capacity bound.
// `--error-limit N` (0 = unlimited) on Agni sets it once for the request before
// parsing.
constexpr size_t default_error_limit = 32;
void set_error_limit(size_t limit);
size_t error_limit();
// Borrow-check work budget multiplier (D53): each function body may spend
// scale x max(F, k x body source bytes) analysis units, then stops with E0002;
// 0 = unlimited. The `--borrow-work-scale N` flag sets this multiplier once,
// before checking starts; it joins the no-op input-manifest context.
constexpr size_t default_borrow_work_scale = 1;
void set_borrow_work_scale(size_t scale);
size_t borrow_work_scale();
// The E0002 note that ends a file's diagnostics at `limit` (parser and semantic
// recovery).
std::string error_limit_note(size_t limit);

// Per-file source bound (entry file, every imported module, `agni fmt` input
// and output). Not a size policy - a program may hold any number of files - but
// a representation limit: runtime panics and allocation traces pass a source
// line and column as i32 (`crux_panic`), and both are at most the file's byte
// count + 1 (Source::position, end-of-file spans included), so a file of at
// most INT32_MAX - 1 bytes always fits.
constexpr size_t source_size_representation_limit = size_t{INT32_MAX} - 1;
// The per-file bound in effect: source_size_representation_limit, unless the
// test-only AGNI_INTERNAL_SOURCE_LIMIT (decimal bytes) lowers it, so boundary
// tests need no 2 GiB files. The override can never raise the bound.
size_t source_size_limit();
// "the per-file source limit of N bytes", for diagnostics.
std::string source_size_limit_text();
// L4 (D-C231): bound on one `@build::embed` file. No policy cap
// (no-arbitrary-limits): the file is held in memory and emitted as one
// constant, so the bound is a representation one, 4 GiB - 1 bytes. The
// test-only AGNI_INTERNAL_EMBED_LIMIT (decimal bytes) lowers it, never raises
// it.
constexpr size_t embed_size_representation_limit = size_t{UINT32_MAX};
size_t embed_size_limit();
// Bound on one `@build::embed_dir` directory: 64 MiB total bytes and 4096 files
// by default, lowered (never raised) by test-only AGNI_INTERNAL_EMBED_DIR_LIMIT
// / AGNI_INTERNAL_EMBED_DIR_MAX_FILES.
constexpr size_t embed_dir_size_ceiling = size_t{64} * 1024 * 1024;
size_t embed_dir_size_limit();
constexpr size_t embed_dir_file_ceiling = 4096;
size_t embed_dir_file_limit();
// Bound on project metadata: agni.toml, agni.lock and the compiler source plan.
// The lock and plan are written by `agni` and grow with the package count (~250
// B per package), so the bound sits far above any real graph and is checked on
// write too: Agni never writes what it would refuse.
constexpr size_t metadata_size_ceiling = size_t{256} * 1024 * 1024;
// metadata_size_ceiling, unless the test-only AGNI_INTERNAL_METADATA_LIMIT
// lowers it.
size_t metadata_size_limit();
// "the N-byte metadata limit", for diagnostics.
std::string metadata_size_limit_text();

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_SOURCE_LIMITS_H_
