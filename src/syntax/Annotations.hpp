#pragma once

// H3.1a (history.md#layout-control "Built-in annotation framework", spec
// section 0 "Built-in annotations"): one registry of the compiler's
// `@ns::name(args)` directives. The parser reads every `@ns::name(args)`
// through it; later phases add rows, not parsing.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace Agni::Annotations
{

// What a directive attaches to (bit set). `c struct` landed in H3.1b2 (D-C57),
// `c union` in H3.1b3.
namespace Target
{
inline constexpr unsigned k_Declaration = 1U << 0U; // any top-level declaration or import (`@target`)
inline constexpr unsigned k_Struct = 1U << 1U;
inline constexpr unsigned k_CStruct = 1U << 2U;
inline constexpr unsigned k_CUnion = 1U << 3U;
inline constexpr unsigned k_Field = 1U << 4U;    // field of a struct / c struct / c union
inline constexpr unsigned k_GpuField = 1U << 5U; // field of a `@layout::gpu` c struct
inline constexpr unsigned k_Static = 1U << 6U;   // module-level `let` / `var`
// L4 (D-C217): an expression; only `@build::embed` / `@build::embed_text`,
// which the parser reads in expression position (Parser::ParseEmbedding),
// never through a declaration stack.
inline constexpr unsigned k_Expression = 1U << 7U;
// R6a.8: an `extern C fn` / `export C fn` (`@link::name`).
inline constexpr unsigned k_CFunction = 1U << 8U;
// SA.6 slice 3 (D-C296): a plain `fn` declaration (`@runtime::builtin`,
// shipped std only).
inline constexpr unsigned k_Function = 1U << 9U;
// H9.2b (D-C69): a field of a `c struct` (`@link::name` = the `load_table`
// symbol).
inline constexpr unsigned k_CField = 1U << 10U;
// UA.1 (D-GX.79): `enum` and `variant` targets for `@meta::annotation(...)`.
inline constexpr unsigned k_Enum = 1U << 11U;
inline constexpr unsigned k_Variant = 1U << 12U;
// Test declarations (`@test::tag(...)`, `@test::serial`).
inline constexpr unsigned k_Test = 1U << 13U;
inline constexpr unsigned k_Interface = 1U << 14U;
inline constexpr unsigned k_TypeAlias = 1U << 15U;
inline constexpr unsigned k_Constant = 1U << 16U;
inline constexpr unsigned k_Distinct = 1U << 17U;
inline constexpr unsigned k_Closure = 1U << 18U;
} // namespace Target

enum class Argument
{
    None,               // `@layout::vec`
    TargetValue,        // `@target::os("windows")`: own E0120-E0122 path (D-C51)
    PowerOfTwo,         // `@layout::align(N)`
    OptionalPowerOfTwo, // `@layout::packed` / `@layout::packed(N)`
    BitWidth,           // `@layout::bits(W)`, W >= 1 (upper bound = field width, H3.3a)
    Choice,             // `@layout::gpu("std140")`: one string of `choices`
    EmbedPath,          // `@build::embed("file")`: a package-relative path literal (L4)
    Symbol,             // `@link::name("sym")`: a C symbol text (R6a.8; checked E0603 /
                        // E0611)
    FeatureList,        // `@codegen::target_feature("avx2", "fma")`: 1+ texts (H7.4,
                        // E0802)
    TargetList,         // `@meta::annotation("field", "struct")`: 1+ texts from
                        // `choices` (UA.1)
    TagList,            // `@test::tag("slow", "gpu")`: 1+ tag texts
    Deprecated,         // `@deprecated`, `@deprecated("...")`, `@deprecated(since =
                        // "...", note = "...")`
};

struct Entry
{
    std::string_view m_Space, m_Name;
    unsigned m_Targets;
    Argument m_Argument;
    std::span<const std::string_view> m_Choices;
    std::string_view m_Attaches; // diagnostic text: "struct, c struct, c union, field, static"
    // The parser rejects valid but unimplemented targets with E0901. Zero means
    // the directive has no effect on any target yet.
    unsigned m_Effective;
};

// Fixed built-in namespaces (spec): `target build link codegen layout runtime
// meta`. Any other namespace is a user annotation (UA.1).
auto ReservedNamespace(std::string_view space) -> bool;
auto Find(std::string_view space, std::string_view name) -> const Entry*;
auto Entries() -> std::span<const Entry>;
// `"builtin_annotations":[...]` body for `agni capabilities`: one object per
// row.
auto CapabilitiesJson() -> std::string;
// Largest `align` / `packed` argument: LLVM's maximum alignment (representation
// limit, D-C55).
constexpr std::uint64_t k_MaxAlignment = std::uint64_t{1} << 32U;

struct DeprecationInfo
{
    std::string m_Since;
    std::string m_Note;
};

auto FormatDeprecationMessage(std::string_view itemName, const DeprecationInfo& info) -> std::string;
auto ParseLeadingDeprecation(std::string_view sourceText, size_t start, size_t end, DeprecationInfo& out) -> bool;

} // namespace Agni::Annotations
