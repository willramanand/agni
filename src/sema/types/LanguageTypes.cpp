#include "sema/types/LanguageTypes.hpp"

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
  const auto* declaration = program.LangStruct(id);
  const auto& spec = LangItemSpec(id);
  if (!declaration || declaration->m_Type.LiteralRole() != spec.m_Literal) {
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
  return declaration->m_Type;
}
Type StringViewType(const Program& program, Source& source, Span span) {
  return LangItemType(program, LangItem::StringView, source, span);
}

}  // namespace Agni
