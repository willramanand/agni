#ifndef AGNI_SRC_PACKAGE_C_INPUTS_H_
#define AGNI_SRC_PACKAGE_C_INPUTS_H_

#include <string>
#include <filesystem>
#include <map>
#include <optional>
#include <vector>
#include <cstddef>
#include <cstdint>


namespace crux::project {

// R6a.9e (D-C236 / D-C237): one `[c-import.<name>]` table. `header` / `includes` are canonical
// paths inside the package root; `module` is the import path (`c::<name>` by default) with
// `::` segments; `defines` are bind-c `NAME` / `NAME=VALUE` texts.
struct CImport {
    std::string name, module;
    std::filesystem::path header;
    std::vector<std::filesystem::path> includes;
    // Slice 3 (D793): read-only roots (`-isystem`: declarations there are not bound) and
    // libclang's builtin headers (stddef.h, D795). `includes` / `system_includes` entries are
    // package-relative or env-rooted (`${NAME}/sub`, canonical, never above $NAME).
    std::vector<std::filesystem::path> system_includes;
    // The canonical `${NAME}` value of each env-rooted entry (no duplicates): what bind-c is
    // confined to for those entries (HX1.7), since an entry itself re-canonicalizes to itself.
    std::vector<std::filesystem::path> env_bases;
    bool clang_builtins = false;
    std::vector<std::string> defines;
    // CI.3 (D-CI3-1): bind-c `--dylib-table` name (empty = no table).
    std::string dylib_table;
};
// Slice 3 (D791): one `[[c_import]]` row of agni.lock: a table's generated output for one
// target. `headers` = BLAKE3 over the package-local inputs bind-c opened (root-relative path +
// digest; SDK / system roots excluded: they differ per machine), `output` = BLAKE3 of the `.agni`.
struct CImportLock {
    std::string name, target, headers, output;
    int64_t generator = 0;
    // CI.1: a vendored table out of date since `bind-c --vendor`: "headers" (package-local
    // headers no longer match the digests its vendored manifest recorded) or "options" (its
    // `[c-import]` config no longer matches the manifest's options digest); "" = current. Not
    // written to the lock: the row keeps the vendored digest, `--locked` fails PKG0007 naming
    // the kind, a plain build warns. A cache table (`check --locked` only) can be "options"
    // too: its config changed since the last build (`vendored` false: the hint is `build`).
    std::string stale;
    bool vendored = false;
    // A vendored manifest from before CI.1 (no options digest): its options are not checked.
    bool options_unchecked = false;
};
inline constexpr size_t max_c_import_lock_entries = 1024;
// G0.3 Phase 2A: declarative `[c-interop]`, `[c-interop.target.<t>]`, `[c-interop.<name>]`.
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CInteropConfig {
    std::vector<std::string> include_dirs;
    std::vector<std::string> system_includes;
    std::vector<std::string> defines;
    std::vector<std::string> libs;
    std::vector<std::string> library_dirs;
    std::vector<std::string> pkg_config;
    std::map<std::string, std::string> headers; // alias -> header spec ("h.h" or "<h.h>")
    std::string header;                         // [c-interop.<name>] header spec
    std::string module;                         // optional override module ("c::<name>" default)
    std::string overlay;
    std::optional<bool> clang_builtins;
    std::string strip_prefix;
    std::string dylib_table;
};
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CInteropSpec {
    CInteropConfig base;
    std::map<std::string, CInteropConfig> targets;
    std::map<std::string, CInteropConfig> named;
    std::map<std::string, std::map<std::string, CInteropConfig>> named_targets;
    bool present = false;
};
inline constexpr size_t max_c_import_target_bytes = 64;
// VG G3a/G3b (PK.2 / PK.2b): `[c-source.<name>]` host C / C++ library source definition.
// Typed fields only (no arbitrary cflags / script hooks). Untrusted manifest bounds below.
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct CSource {
    std::string name;
    std::string lang = "c"; // "c" or "c++"
    std::string std_ver;    // "c99"|"c11"|"c17"|"c23" (default c11) / "c++17"|"c++20"
    std::string git, rev;
    std::filesystem::path path, subdir;
    std::vector<std::filesystem::path> files;
    std::vector<std::filesystem::path> includes;
    std::map<std::string, std::string> defines;
    std::vector<std::filesystem::path> headers;
    std::string module;
    std::string license;
    std::filesystem::path notice;
    std::map<std::string, std::vector<std::string>> links;
    std::string feature;
    std::string symbol_prefix;
};
struct CSourceLock {
    std::string name, source, git, rev, checksum, license, notice;
};
inline constexpr size_t max_c_sources = 32;
inline constexpr size_t max_c_source_files = 256;
inline constexpr size_t max_c_source_includes = 64;
inline constexpr size_t max_c_source_defines = 128;
inline constexpr size_t max_c_source_define_bytes = 1024;
inline constexpr size_t max_c_source_total_bytes = size_t{64} * 1024;
inline constexpr size_t max_c_source_lock_entries = 256;
// Bounds on `[c-import.*]` (untrusted manifest, D985): tables, include roots, defines, one
// define's bytes, and every c-import string together.
inline constexpr size_t max_c_imports = 64;
inline constexpr size_t max_c_import_includes = 64;
inline constexpr size_t max_c_import_defines = 256;
inline constexpr size_t max_c_import_define_bytes = 1024;
inline constexpr size_t max_c_import_total_bytes = size_t{64} * 1024;

}  // namespace crux::project

#endif  // AGNI_SRC_PACKAGE_C_INPUTS_H_
