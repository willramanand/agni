#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{

// Skip path whitespace and comments in [at, end).
auto SkipPathTrivia(const std::string& text, size_t at, size_t end) -> size_t;

// Identifier spans of a '::'/'.'-joined path starting at `start` (a leading '.'
// is skipped).
auto PathSpans(const std::string& text, size_t start, size_t end) -> std::vector<Span>;
// Identifier path following `keyword` inside `within`, skipping comments and
// text literals.
auto KeywordPath(const std::string& text, Span within, const std::string& keyword) -> std::vector<Span>;
// Path of the file's module declaration: only when `module` is the first token,
// else empty.
auto ModuleDeclarationPath(const std::string& text) -> std::vector<Span>;
// First identifier token equal to `name` inside `within`; empty span when
// absent.
auto IdentifierSpan(const std::string& text, Span within, const std::string& name) -> Span;
// Identifier immediately preceding `before`, separated by optional trivia and
// `separator`.
auto IdentifierBefore(const std::string& text, size_t before, char separator) -> Span;
// Identifier following `after`, separated by optional trivia and a '.' member
// access.
auto MemberAfter(const std::string& text, size_t after) -> Span;

} // namespace Agni
