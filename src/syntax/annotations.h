#ifndef AGNI_SRC_SYNTAX_ANNOTATIONS_H_
#define AGNI_SRC_SYNTAX_ANNOTATIONS_H_

// H3.1a (history.md#layout-control "Built-in annotation framework", spec
// section 0 "Built-in annotations"): one registry of the compiler's
// `@ns::name(args)` directives. The parser reads every `@ns::name(args)`
// through it; later phases add rows, not parsing.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace crux::annotations {

// What a directive attaches to (bit set). `c struct` landed in H3.1b2 (D-C57),
// `c union` in H3.1b3.
enum Target : unsigned {
  kDeclaration = 1U << 0,  // any top-level declaration or import (`@target`)
  kStruct = 1U << 1,
  kCStruct = 1U << 2,
  kCUnion = 1U << 3,
  kField = 1U << 4,     // field of a struct / c struct / c union
  kGpuField = 1U << 5,  // field of a `@layout::gpu` c struct
  kStatic = 1U << 6,    // module-level `let` / `var`
  // L4 (D-C217): an expression; only `@build::embed` / `@build::embed_text`,
  // which the parser reads in expression position (Parser::embedding), never
  // through a declaration stack.
  kExpression = 1U << 7,
  // R6a.8: an `extern C fn` / `export C fn` (`@link::name`).
  kCFunction = 1U << 8,
  // SA.6 slice 3 (D-C296): a plain `fn` declaration (`@runtime::builtin`,
  // shipped std only).
  kFunction = 1U << 9,
  // H9.2b (D-C69): a field of a `c struct` (`@link::name` = the `load_table`
  // symbol).
  kCField = 1U << 10,
  // UA.1 (D-GX.79): `enum` and `variant` targets for `@meta::annotation(...)`.
  kEnum = 1U << 11,
  kVariant = 1U << 12,
  // Test declarations (`@test::tag(...)`, `@test::serial`).
  kTest = 1U << 13,
  kInterface = 1U << 14,
  kTypeAlias = 1U << 15,
  kConstant = 1U << 16,
  kDistinct = 1U << 17,
};

enum class Argument {
  kNone,                // `@layout::vec`
  kTargetValue,         // `@target::os("windows")`: own E0120-E0122 path (D-C51)
  kPowerOfTwo,          // `@layout::align(N)`
  kOptionalPowerOfTwo,  // `@layout::packed` / `@layout::packed(N)`
  kBitWidth,     // `@layout::bits(W)`, W >= 1 (upper bound = field width, H3.3a)
  kChoice,       // `@layout::gpu("std140")`: one string of `choices`
  kEmbedPath,    // `@build::embed("file")`: a package-relative path literal (L4)
  kSymbol,       // `@link::name("sym")`: a C symbol text (R6a.8; checked E0603 /
                // E0611)
  kFeatureList,  // `@codegen::target_feature("avx2", "fma")`: 1+ texts (H7.4,
                // E0802)
  kTargetList,   // `@meta::annotation("field", "struct")`: 1+ texts from
                // `choices` (UA.1)
  kTagList,      // `@test::tag("slow", "gpu")`: 1+ tag texts
  kDeprecated,   // `@deprecated`, `@deprecated("...")`, `@deprecated(since =
                // "...", note = "...")`
};

struct Entry {
  std::string_view space, name;
  unsigned targets;
  Argument argument;
  std::span<const std::string_view> choices;
  std::string_view
      attaches;  // diagnostic text: "struct, c struct, c union, field, static"
  // The parser rejects valid but unimplemented targets with E0901. Zero means
  // the directive has no effect on any target yet.
  unsigned effective;
};

// Fixed built-in namespaces (spec): `target build link codegen layout runtime
// meta`. Any other namespace is a user annotation (UA.1).
bool ReservedNamespace(std::string_view space);
const Entry* Find(std::string_view space, std::string_view name);
std::span<const Entry> Entries();
// `"builtin_annotations":[...]` body for `agni capabilities`: one object per
// row.
std::string CapabilitiesJson();
// Largest `align` / `packed` argument: LLVM's maximum alignment (representation
// limit, D-C55).
constexpr std::uint64_t kMaxAlignment = std::uint64_t{1} << 32U;

struct DeprecationInfo {
  std::string since;
  std::string note;
};

std::string FormatDeprecationMessage(std::string_view item_name,
                                       const DeprecationInfo& info);
bool ParseLeadingDeprecation(std::string_view source_text, size_t start,
                               size_t end, DeprecationInfo& out);

}  // namespace crux::annotations

#endif  // AGNI_SRC_SYNTAX_ANNOTATIONS_H_
