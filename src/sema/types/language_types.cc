#include "sema/types/language_types.h"

#include <string>

#include "diagnostics/Recovery.hpp"
#include "language/LangItems.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"

namespace Agni {

// An incomplete editor overlay may omit a required declaration. Report the
// missing role at its use before constructing a concrete type or an instance.
const Structure* RequireLangStruct(const Program& program, LangItem id,
                                   Source& source, Span span) {
  const auto* declaration = program.lang_struct(id);
  const auto& spec = LangItemSpec(id);
  if (!declaration || declaration->type.literal_role() != spec.m_Literal) {
    RecordThreadStop(
        source, "E0801",
        "missing shipped lang item '" + std::string(spec.Name()) + "'", span);
    return nullptr;
  }
  return declaration;
}
Type LangItemType(const Program& program, LangItem id, Source& source,
                  Span span) {
  const auto* declaration = RequireLangStruct(program, id, source, span);
  if (HasThreadBail() || !declaration) {
    return {};
  }
  return declaration->type;
}
Type StringViewType(const Program& program, Source& source, Span span) {
  return LangItemType(program, LangItem::StringView, source, span);
}

}  // namespace Agni
