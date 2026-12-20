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
enum Target : unsigned
{
    Declaration = 1U << 0, // any top-level declaration or import (`@target`)
    Struct = 1U << 1,
    CStruct = 1U << 2,
    CUnion = 1U << 3,
    Field = 1U << 4,    // field of a struct / c struct / c union
    GpuField = 1U << 5, // field of a `@layout::gpu` c struct
    Static = 1U << 6,   // module-level `let` / `var`
    // L4 (D-C217): an expression; only `@build::embed` / `@build::embed_text`,
    // which the parser reads in expression position (Parser::ParseEmbedding),
    // never through a declaration stack.
    Expression = 1U << 7,
    // R6a.8: an `extern C fn` / `export C fn` (`@link::name`).
    CFunction = 1U << 8,
    // SA.6 slice 3 (D-C296): a plain `fn` declaration (`@runtime::builtin`,
    // shipped std only).
    Function = 1U << 9,
    // H9.2b (D-C69): a field of a `c struct` (`@link::name` = the `load_table`
    // symbol).
    CField = 1U << 10,
    // UA.1 (D-GX.79): `enum` and `variant` targets for `@meta::annotation(...)`.
    Enum = 1U << 11,
    Variant = 1U << 12,
    // Test declarations (`@test::tag(...)`, `@test::serial`).
    Test = 1U << 13,
    Interface = 1U << 14,
    TypeAlias = 1U << 15,
    Constant = 1U << 16,
    Distinct = 1U << 17,
};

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
