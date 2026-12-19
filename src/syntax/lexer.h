#ifndef AGNI_SRC_SYNTAX_LEXER_H_
#define AGNI_SRC_SYNTAX_LEXER_H_

#include <cstddef>
#include <vector>

#include "source/source_file.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace crux {

std::vector<Token> lex(Source& source, std::vector<Trivia>* trivia = nullptr);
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
std::vector<InterpolationHole> interpolation_holes(Source& source,
                                                   size_t start);
std::vector<Token> lex_interpolation_hole(Source& source, size_t from,
                                          size_t to);

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_LEXER_H_
