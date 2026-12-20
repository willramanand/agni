#include "sema/passes/error_wraps.h"

#include <cstddef>
#include <vector>

#include "model/Declarations.hpp"
#include "model/Display.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"

namespace Agni {

SemaBailKind CheckWrapTarget(Source& source, const Field& cause) {
  if ((cause.type.form != Type::Named && cause.type.form != Type::Parameter) ||
      cause.type.is_tuple_type()) {
    return FailNonThrowing(
        source, "E0305",
        "`wraps` needs a nominal error type; " + display_type(cause.type) +
            " (tuple, optional, reference, owner, pointer, array or Result) "
            "cannot be wrapped",
        cause.span);
  }
  return SemaBailKind::None;
}
SemaBailKind CheckWraps(Source& source, const Enumeration& enumeration) {
  std::vector<const Variant*> wraps;
  for (const auto& variant : enumeration.variants) {
    if (variant.wraps) {
      wraps.push_back(&variant);
    }
  }
  for (size_t i = 0; i < wraps.size(); ++i) {
    const auto& target = wraps[i]->fields[0].type;
    const auto& span = wraps[i]->fields[0].span;
    if (target.form == Type::Parameter && wraps.size() > 1) {
      return FailNonThrowing(
          source, "E0304",
          "a variant wrapping type parameter " + target.name +
              " must be the enum's only `wraps` variant (an instance "
              "could wrap one type twice)",
          span);
    }
    for (size_t j = 0; j < i; ++j) {
      if (wraps[j]->fields[0].type == target) {
        return FailNonThrowing(
            source, "E0304",
            "variants '" + wraps[j]->name + "' and '" + wraps[i]->name +
                "' both wrap " + display_type(target),
            span);
      }
    }
  }
  return SemaBailKind::None;
}

}  // namespace Agni
