#ifndef AGNI_SRC_SYNTAX_LEXER_INTERNAL_H_
#define AGNI_SRC_SYNTAX_LEXER_INTERNAL_H_

#include <cstddef>
#include <unordered_map>
#include <vector>

#include "syntax/lexer.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace Agni {
struct Source;
namespace syntax_internal {
inline bool Alpha(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
inline bool Digit(char c) { return c >= '0' && c <= '9'; }

// Extent + holes of each interpolated literal one parse scanned, by its `$`
// offset: a nested literal is scanned once, not again at every enclosing level
// (linear in the literal).
struct InterpolationScan {
  size_t end;
  std::vector<InterpolationHole> holes;
};
using InterpolationScans = std::unordered_map<size_t, InterpolationScan>;
[[nodiscard]] bool TryScanInterpolated(Source& s, size_t start,
                                       std::vector<InterpolationHole>* holes,
                                       size_t depth, InterpolationScans* scans,
                                       size_t& end_out);

// Lexes s.text[i, n): the whole file, or one interpolation hole's expression
// (history.md#string-format F0; the hole's extent was already scanned, so no
// token crosses n). With `scans` (a hole), a nested `$"` token keeps only its
// opener as text: the parser reads it by span, and copying the whole literal at
// every level would be quadratic.
[[nodiscard]] bool TryLexRange(Source& s, size_t i, size_t n,
                               std::vector<Trivia>* trivia,
                               std::vector<Token>& out,
                               InterpolationScans* scans = nullptr);

}  // namespace syntax_internal
}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_LEXER_INTERNAL_H_
