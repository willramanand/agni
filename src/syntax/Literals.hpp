#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "source/SourceFile.hpp"
#include "syntax/Token.hpp"

namespace Agni
{

// Decodes the char / byte literal starting at `at` (`'x'` or `b'x'`), reporting
// E0008 / E0009; `at` moves past the closing quote. The lexer and the parser
// share it (R2 step 1).
auto TryScanCharLiteral(Source& source, size_t& at, uint32_t& out) -> bool;
auto TryDecodeText(Source& source, const Token& token, std::string& out) -> bool;
// R6a.9f: decodes a `c"..."` / `w"..."` token (text keeps the prefix) like a
// plain literal; an interior NUL (`\0`) is E0010, since C would see the string
// end there (D-C262).
auto TryDecodeCText(Source& source, const Token& token, std::string& out) -> bool;
// R6a.9g (D-C280): decodes a `b"..."` token (text keeps the prefix) to raw
// bytes: ASCII source bytes plus `\n \r \t \0 \\ \' \" \xNN`; non-ASCII is
// E0009, any other escape E0007.
auto TryDecodeByteText(Source& source, const Token& token, std::string& out) -> bool;
// Interpolated raw literal `"""..."""` (token.text) with each hole masked to
// one U+0001 byte: mark i sits at text offset `at` and stands for `length`
// source bytes, so error offsets map back to the source (a hole costs one byte
// per level, not its whole nested extent).
struct RawHoleMark
{
    size_t m_At, m_Length;
};
auto TryDecodeRawMasked(Source& source, const Token& token, const std::vector<RawHoleMark>& marks, std::string& out)
    -> bool;

// Wave R6e bridges for out-of-scope callers (e.g. src/lsp/NavigationSites.cpp).
auto ScanCharLiteral(Source& source, size_t& at) -> uint32_t;
auto DecodeText(Source& source, const Token& token) -> std::string;
auto DecodeByteText(Source& source, const Token& token) -> std::string;

} // namespace Agni
