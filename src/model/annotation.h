#ifndef AGNI_SRC_MODEL_ANNOTATION_H_
#define AGNI_SRC_MODEL_ANNOTATION_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni {

// One build condition (spec 16 "Build conditions"). A leaf tests
// `predicate("value")`: a target predicate (`os`, `arch`, `family`, `abi`,
// `env`, `endian`, `pointer_width`) or a build one
// (`build::profile`, `build::feature`). H5.1: `any` / `all` / `not` nodes hold
// their operands in `children`. A declaration's list of conditions = its
// stacked annotations, ANDed.
struct TargetPredicate {
  enum Kind : uint8_t { Leaf, Any, All, Not };
  std::string predicate, value;
  Span span;
  std::vector<TargetPredicate> children = {};
  Kind kind = Leaf;
};
// H3.1a: one non-target built-in directive (`@layout::align(16)`), checked
// against the src/syntax/annotations.h registry at parse; number / text = its
// literal argument, if any.
struct BuiltinAnnotation {
  std::string space, name;
  std::optional<unsigned long long> number;
  std::optional<std::string> text;
  Span span;
  // H7.4: the texts after the first (`@codegen::target_feature("avx2",
  // "fma")`).
  std::vector<std::string> more_texts = {};
  // H3.1b3 (D692 leftover): a named const argument (`PAGE`, `m.PAGE`), folded
  // into `number` by the checker before any layout reads it (E0802 when it is
  // no fitting const).
  std::optional<std::string> constant = std::nullopt;
  Span constant_span = {};
};
// UA.1 (docs/history.md#user-annotations): one user annotation `@m::X [{ ...
// }]` attached to a struct, enum, field, variant, or fn declaration.
struct Expr;
struct UserAnnotation {
  std::string path;
  std::vector<Span> segment_spans = {};
  Span path_span = {};
  Span span = {};
  std::shared_ptr<Expr> init;
  // Populated by the checker after resolving and evaluating against
  // `@meta::annotation`:
  std::string resolved_struct;  // `<defining_module>.<Struct>`
  std::string
      canonical_value;  // injective text for interface_text and layout_text
  std::string display_value;  // human-readable text for LSP hover
  std::shared_ptr<Expr> evaluated;
};

}  // namespace Agni

#endif  // AGNI_SRC_MODEL_ANNOTATION_H_
