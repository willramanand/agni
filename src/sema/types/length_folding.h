#ifndef AGNI_SRC_SEMA_TYPES_LENGTH_FOLDING_H_
#define AGNI_SRC_SEMA_TYPES_LENGTH_FOLDING_H_

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "model/Ast.hpp"
#include "model/WideConstant.hpp"
#include "sema/types/resolve.h"
#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Unit;
struct GenericParam;
struct Type;
struct Source;
const GenericParam* ConstParameter(const Program& program,
                                   std::string_view name);
std::optional<Wide> FindCheckedIntConstant(Program& program, Unit& unit,
                                           const std::string& name, Span span,
                                           const LocalNames* locals,
                                           const char* context,
                                           bool require_found);

// A top-level fold isolates the placeholder flag from enclosing work, even
// when the entire expression is a single unresolved parameter.
class PlaceholderScope {
 public:
  PlaceholderScope();
  ~PlaceholderScope();
  PlaceholderScope(const PlaceholderScope&) = delete;
  PlaceholderScope& operator=(const PlaceholderScope&) = delete;

 private:
  bool saved_;
};
struct LengthFold {
  Wide value = 0;
  E expr;
};

LengthFold FoldLengthNode(Program& program, Unit& unit, const Expr& e,
                          const LocalNames* locals);
Wide FoldLengthValue(Program& program, Unit& unit, const Expr& e,
                     const LocalNames* locals);
uint64_t FoldLength(Program& program, Unit& unit, const Expr& e,
                    const LocalNames* locals);
Type ResolveArrayType(Program& program, Unit& unit, Type element,
                      const Expr& length_expr, const LocalNames* locals);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_LENGTH_FOLDING_H_
