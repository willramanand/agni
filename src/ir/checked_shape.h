#ifndef AGNI_SRC_IR_CHECKED_SHAPE_H_
#define AGNI_SRC_IR_CHECKED_SHAPE_H_

#include <optional>
#include <set>
#include <string>

#include "lowering/builder.hpp"

namespace crux {

struct Program;
struct Type;
// Returns no shape for unsized or unresolved types. The result references
// storage owned by types. The caller supplies its recursion guard.
std::optional<lowering::IrType> CheckedIrShape(lowering::IrTypes& types,
                                               const Program& program,
                                               const Type& t,
                                               std::set<std::string>& open);

}  // namespace crux

#endif  // AGNI_SRC_IR_CHECKED_SHAPE_H_
