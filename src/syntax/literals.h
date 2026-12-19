#ifndef AGNI_SRC_SYNTAX_LITERALS_H_
#define AGNI_SRC_SYNTAX_LITERALS_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "source/source_file.h"
#include "syntax/token.h"

namespace crux {

// Decodes the char / byte literal starting at `at` (`'x'` or `b'x'`), reporting
// E0008 / E0009; `at` moves past the closing quote. The lexer and the parser
// share it (R2 step 1).
uint32_t scan_char_literal(Source& source, size_t& at);
std::string decode_text(Source& source, const Token& token);
// R6a.9f: decodes a `c"..."` / `w"..."` token (text keeps the prefix) like a
// plain literal; an interior NUL (`\0`) is E0010, since C would see the string
// end there (D-C262).
std::string decode_c_text(Source& source, const Token& token);
// R6a.9g (D-C280): decodes a `b"..."` token (text keeps the prefix) to raw
// bytes: ASCII source bytes plus `\n \r \t \0 \\ \' \" \xNN`; non-ASCII is
// E0009, any other escape E0007.
std::string decode_byte_text(Source& source, const Token& token);
// Interpolated raw literal `"""..."""` (token.text) with each hole masked to
// one U+0001 byte: mark i sits at text offset `at` and stands for `length`
// source bytes, so error offsets map back to the source (a hole costs one byte
// per level, not its whole nested extent).
struct RawHoleMark {
  size_t at, length;
};
std::string decode_raw_masked(Source& source, const Token& token,
                              const std::vector<RawHoleMark>& marks);

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_LITERALS_H_
