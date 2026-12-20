#ifndef AGNI_SRC_FFI_BIND_C_OPTIONS_HPP_
#define AGNI_SRC_FFI_BIND_C_OPTIONS_HPP_

#include <cstddef>
#include <expected>
#include <filesystem>
#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace Agni::BindC
{

namespace Fs = std::filesystem;

struct Options
{
    Fs::path m_Header;
    std::string m_RawHeader;
    std::string m_Module;
    std::string m_Target;
    std::vector<Fs::path> m_Includes;
    std::vector<std::string> m_Defines;
    std::optional<Fs::path> m_Sysroot;
    // R6a.9d: trusted `-isystem` roots whose declarations are not bound (clang's
    // builtin headers, a C runtime / SDK's support headers).
    std::vector<Fs::path> m_SystemIncludes;
    // R6a.9e slice 3 (D795): add libclang's own builtin headers (stddef.h,
    // stdint.h) as the last system root, found beside the configured libclang
    // without loading it.
    bool m_ClangBuiltins = false;
    Fs::path m_Out;
    // HX1.7 (L1604): `agni build` passes the package root (+ env-rooted include
    // dirs): the manifest checked its paths at parse; a link swapped in since
    // then resolves outside here.
    std::vector<Fs::path> m_Confine;
    // R6a.9e slice 3 (D794): wall-clock budget for the libclang work (parse +
    // collect).
    unsigned m_TimeoutSeconds = 600;
    // H9.3a (D-C74): annotation overlay TOML (hand-written or
    // scripts/vk_overlay.py output).
    std::optional<Fs::path> m_Overlay;
    std::string m_OverlayDigest; // set by generate(): part of the cache key
    // H9.3b (D-C71): bind CINTERFACE COM declarations as interfaces + wrappers
    // (Windows only).
    bool m_Com = false;
    // H9.3d (D-C398): interfaces that also get an Agni implementation (`XImpl`,
    // `X.implement`); sorted + unique specs `X` or `X:Base1,Base2` (D-C399: the
    // bases QueryInterface also answers), a vector so Options stays
    // nothrow-constructible.
    std::vector<std::string> m_ComImplement;
    // NC.1 (history.md#vortex-net-crypto): strip a vendored-C symbol prefix
    // (`crux_<lib>_<maj>_<min>_`) from bound Agni function names while keeping
    // `@link::name("<prefixed>")`.
    std::string m_StripPrefix;
    // CI.3 (D-CI3-1): also emit `pub reflect c struct <name>`, one extern
    // fn-pointer field per bound function, for std::dylib `load_table` /
    // `resolve_table` (empty = off).
    std::string m_DylibTable;
    // G0.3 Phase 1 options: `--cimport`, request-keyed `--cache-dir`,
    // `--pkg-config`, `${ENV}`, string `#define` -> `CStr`, and clang AST + `-E
    // -dM` fallback.
    bool m_CimportMode = false;
    bool m_StringMacros = false;
    bool m_DependencyMode = false;
    bool m_ClangFallback = false;
    bool m_ForceClangFallback = false;
    Fs::path m_CallerDir;
    Fs::path m_CacheDir;
    std::string m_ClangBin;
    std::string m_PkgConfigBin;
    std::vector<std::string> m_PkgConfigs;
    std::vector<std::string> m_EnvIncludes;
    std::vector<std::string> m_EnvSystemIncludes;
};

// CI.3 (D-CI3-1): bounds on the dylib table built from an (untrusted-ish)
// header.
inline constexpr size_t k_DylibTableMaxFields = 65536;
inline constexpr size_t k_DylibTableMaxSymbol = 1024;
inline constexpr size_t k_DylibTableMaxName = 255;

auto AsciiCIdentifier(std::string_view name) -> bool;
auto ReservedTypeName(const std::string& name) -> bool;

// Joins the parts into one string with a single allocation (a `+` chain makes a
// temporary per operator: clang-tidy
// performance-inefficient-string-concatenation).
template <typename... Parts>
auto Cat(const Parts&... parts) -> std::string
{
    std::string out;
    out.reserve((std::string_view(parts).size() + ... + 0));
    (out.append(std::string_view(parts)), ...);
    return out;
}

auto AgniName(const std::string& cName) -> std::string;
auto ModulePathOk(std::string_view path) -> bool;
auto CanonicalOrEmpty(const Fs::path& path) -> Fs::path;
auto Under(const Fs::path& file, const Fs::path& root) -> bool;
[[nodiscard]]
auto ParseOptions(int argc, char** argv) -> std::expected<Options, std::string>;
void Usage(std::ostream& out);

} // namespace Agni::BindC

#endif // AGNI_SRC_FFI_BIND_C_OPTIONS_HPP_
