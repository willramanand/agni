#ifndef AGNI_SRC_SYNTAX_LEXER_H_
#define AGNI_SRC_SYNTAX_LEXER_H_

#include <cstddef>
#include <vector>

#include "source/SourceFile.hpp"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace Agni {

[[nodiscard]] bool TryLex(Source& source, std::vector<Token>& out,
                          std::vector<Trivia>* trivia = nullptr);
std::vector<Token> Lex(Source& source, std::vector<Trivia>* trivia = nullptr);
// One `{expr[,alignment][:format]}` hole of an interpolated literal
// (history.md#string-format Syntax): `open` / `close` index its braces, the
// expression is [open + 1, split), the alignment / format text (if any) [split,
// close).
struct InterpolationHole {
  size_t open, split, close;
};
// Editor reads of an interpolated literal (c-lsp-interp): the holes of the `$"`
// / `$"""` literal whose `$` is at `start`, and the tokens of one hole
// expression [from, to) (a nested
// `$"` token keeps only its opener as text: read it by span). Both fail like
// the lexer.
[[nodiscard]] bool TryInterpolationHoles(Source& source, size_t start,
                                         std::vector<InterpolationHole>& out);
[[nodiscard]] bool TryLexInterpolationHole(Source& source, size_t from,
                                           size_t to, std::vector<Token>& out);
std::vector<InterpolationHole> InterpolationHoles(Source& source, size_t start);
std::vector<Token> LexInterpolationHole(Source& source, size_t from, size_t to);

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_LEXER_H_
