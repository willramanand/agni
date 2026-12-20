#ifndef AGNI_SRC_SEMA_BODY_PATTERN_VALUES_H_
#define AGNI_SRC_SEMA_BODY_PATTERN_VALUES_H_

#include "model/Ast.hpp"
#include "model/WideConstant.hpp"

namespace Agni {

struct Source;
struct Program;
struct Type;
struct Variant;
void CheckVariantGate(Source& source, const MatchArm& arm,
                      const Variant& variant);
Wide PatternConstant(const Program& program, Source& source, const Type& type,
                     const Expr& value);
MatchArm::FieldTest::Range SubpatternRange(Source& source,
                                           const MatchValuePattern& pattern,
                                           Wide low, Wide high);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_PATTERN_VALUES_H_
