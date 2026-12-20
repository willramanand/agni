#pragma once

#include <cstddef>
#include <unordered_map>
#include <vector>

#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni
{
struct Source;
namespace SyntaxInternal
{
inline auto Alpha(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
inline auto Digit(char c) -> bool
{
    return c >= '0' && c <= '9';
}

// Extent + holes of each interpolated literal one parse scanned, by its `$`
// offset: a nested literal is scanned once, not again at every enclosing level
// (linear in the literal).
struct InterpolationScan
{
    size_t m_End;
    std::vector<InterpolationHole> m_Holes;
};
using InterpolationScans = std::unordered_map<size_t, InterpolationScan>;
[[nodiscard]]
auto TryScanInterpolated(Source& s, size_t start, std::vector<InterpolationHole>* holes, size_t depth,
                         InterpolationScans* scans, size_t& endOut) -> bool;

// Lexes s.text[i, n): the whole file, or one interpolation hole's expression
// (history.md#string-format F0; the hole's extent was already scanned, so no
// token crosses n). With `scans` (a hole), a nested `$"` token keeps only its
// opener as text: the parser reads it by span, and copying the whole literal at
// every level would be quadratic.
[[nodiscard]]
auto TryLexRange(Source& s, size_t i, size_t n, std::vector<Trivia>* trivia, std::vector<Token>& out,
                 InterpolationScans* scans = nullptr) -> bool;

} // namespace SyntaxInternal
} // namespace Agni
