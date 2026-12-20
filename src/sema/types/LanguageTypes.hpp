#pragma once

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Structure;
struct Source;
struct Type;
enum class LangItem;

// Lookup must validate the literal role even for partially loaded editor units.
auto RequireLangStruct(const Program& program, LangItem id, Source& source, Span span) -> const Structure*;
auto LangItemType(const Program& program, LangItem id, Source& source, Span span) -> Type;
auto StringViewType(const Program& program, Source& source, Span span) -> Type;

} // namespace Agni
