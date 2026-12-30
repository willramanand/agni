#pragma once

#include <cstddef>
#include <vector>

#include "source/SourceFile.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni
{

[[nodiscard]]
auto TryLex(Source& source, std::vector<Token>& out, std::vector<Trivia>* trivia = nullptr) -> bool;
auto Lex(Source& source, std::vector<Trivia>* trivia = nullptr) -> std::vector<Token>;
// One `{expr[,alignment][:format]}` hole of an interpolated literal
// (history.md#string-format Syntax): `open` / `close` index its braces, the
// expression is [open + 1, split), the alignment / format text (if any) [split,
// close).
struct InterpolationHole
{
    size_t m_Open, m_Split, m_Close;
};
// Editor reads of an interpolated literal (c-lsp-interp): the holes of the `$"`
// / `$"""` literal whose `$` is at `start`, and the tokens of one hole
// expression [from, to) (a nested
// `$"` token keeps only its opener as text: read it by span). Both fail like
// the lexer.
[[nodiscard]]
auto TryInterpolationHoles(Source& source, size_t start, std::vector<InterpolationHole>& out) -> bool;
[[nodiscard]]
auto TryLexInterpolationHole(Source& source, size_t from, size_t to, std::vector<Token>& out) -> bool;
auto InterpolationHoles(Source& source, size_t start) -> std::vector<InterpolationHole>;
auto LexInterpolationHole(Source& source, size_t from, size_t to) -> std::vector<Token>;

} // namespace Agni
