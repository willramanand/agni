#pragma once

#include <string_view>

#include "source/Span.hpp"

namespace Agni
{

struct Program;
struct Source;
struct Type;
struct Expr;
auto MayNeedDrop(const Type& type) -> bool;
void FailForeignDestructure(const Program& program, Source& s, const Type& type, std::string_view what, Span span);
void FailUnconsumed(const Program& program, Source& s, const Type& type, std::string_view what, Span span,
                    const Expr* value = nullptr, const char* operation = "match-pattern");

} // namespace Agni
