#pragma once

#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Structure;
struct Source;
struct Type;
enum class LangItem;

// Lookup must validate the literal role even for partially loaded editor units.
const Structure* RequireLangStruct(const Program& program, LangItem id,
                                   Source& source, Span span);
Type LangItemType(const Program& program, LangItem id, Source& source,
                  Span span);
Type StringViewType(const Program& program, Source& source, Span span);

}  // namespace Agni
