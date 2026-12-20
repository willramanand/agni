#include "sema/types/language_types.h"

#include <string>

#include "language/lang_items.h"
#include "model/declarations.h"
#include "model/program.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"

namespace crux {

// An incomplete editor overlay may omit a required declaration. Report the
// missing role at its use before constructing a concrete type or an instance.
const Structure* RequireLangStruct(const Program& program, LangItem id,
                                   Source& source, Span span) {
  const auto* declaration = program.lang_struct(id);
  const auto& spec = lang_item_spec(id);
  if (!declaration || declaration->type.literal_role() != spec.literal) {
    source.fail("E0801",
                "missing shipped lang item '" + std::string(spec.name()) + "'",
                span);
  }
  return declaration;
}
Type LangItemType(const Program& program, LangItem id, Source& source,
                  Span span) {
  return RequireLangStruct(program, id, source, span)->type;
}
Type StringViewType(const Program& program, Source& source, Span span) {
  return LangItemType(program, LangItem::StringView, source, span);
}

}  // namespace crux
