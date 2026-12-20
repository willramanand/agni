#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

// One build condition (spec 16 "Build conditions"). A leaf tests
// `predicate("value")`: a target predicate (`os`, `arch`, `family`, `abi`,
// `env`, `endian`, `pointer_width`) or a build one
// (`build::profile`, `build::feature`). H5.1: `any` / `all` / `not` nodes hold
// their operands in `children`. A declaration's list of conditions = its
// stacked annotations, ANDed.
struct TargetPredicate
{
    enum class Kind : uint8_t
    {
        Leaf,
        Any,
        All,
        Not
    };
    std::string m_Predicate;
    std::string m_Value;
    Span m_Span;
    std::vector<TargetPredicate> m_Children = {};
    Kind m_Kind = Kind::Leaf;
};
// H3.1a: one non-target built-in directive (`@layout::align(16)`), checked
// against the src/syntax/annotations.h registry at parse; number / text = its
// literal argument, if any.
struct BuiltinAnnotation
{
    std::string m_Space, m_Name;
    std::optional<unsigned long long> m_Number;
    std::optional<std::string> m_Text;
    Span m_Span;
    // H7.4: the texts after the first (`@codegen::target_feature("avx2",
    // "fma")`).
    std::vector<std::string> m_MoreTexts = {};
    // H3.1b3 (D692 leftover): a named const argument (`PAGE`, `m.PAGE`), folded
    // into `number` by the checker before any layout reads it (E0802 when it is
    // no fitting const).
    std::optional<std::string> m_Constant = std::nullopt;
    Span m_ConstantSpan = {};
};
// UA.1 (docs/history.md#user-annotations): one user annotation `@m::X [{ ...
// }]` attached to a struct, enum, field, variant, or fn declaration.
struct Expr;
struct UserAnnotation
{
    std::string m_Path;
    std::vector<Span> m_SegmentSpans = {};
    Span m_PathSpan = {};
    Span m_Span = {};
    std::shared_ptr<Expr> m_Init;
    // Populated by the checker after resolving and evaluating against
    // `@meta::annotation`:
    std::string m_ResolvedStruct; // `<defining_module>.<Struct>`
    std::string m_CanonicalValue; // injective text for interface_text and layout_text
    std::string m_DisplayValue;   // human-readable text for LSP hover
    std::shared_ptr<Expr> m_Evaluated;
};

} // namespace Agni
