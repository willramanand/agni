#ifndef AGNI_SRC_SYNTAX_PATH_SPANS_H_
#define AGNI_SRC_SYNTAX_PATH_SPANS_H_

#include <cstddef>
#include <string>
#include <vector>

#include "source/span.h"

namespace crux {

// Skip path whitespace and comments in [at, end).
size_t SkipPathTrivia(const std::string& text, size_t at, size_t end);

// Identifier spans of a '::'/'.'-joined path starting at `start` (a leading '.'
// is skipped).
std::vector<Span> path_spans(const std::string& text, size_t start, size_t end);
// Identifier path following `keyword` inside `within`, skipping comments and
// text literals.
std::vector<Span> keyword_path(const std::string& text, Span within,
                               const std::string& keyword);
// Path of the file's module declaration: only when `module` is the first token,
// else empty.
std::vector<Span> module_declaration_path(const std::string& text);
// First identifier token equal to `name` inside `within`; empty span when
// absent.
Span identifier_span(const std::string& text, Span within,
                     const std::string& name);
// Identifier immediately preceding `before`, separated by optional trivia and
// `separator`.
Span identifier_before(const std::string& text, size_t before, char separator);
// Identifier following `after`, separated by optional trivia and a '.' member
// access.
Span member_after(const std::string& text, size_t after);

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_PATH_SPANS_H_
