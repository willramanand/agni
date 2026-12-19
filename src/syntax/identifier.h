#ifndef AGNI_SRC_SYNTAX_IDENTIFIER_H_
#define AGNI_SRC_SYNTAX_IDENTIFIER_H_

#include <string_view>

namespace crux {

// The parser's reserved words (never identifiers), and whether `word` lexes as
// one identifier token that is not reserved (editor rename, D214).
bool reserved_word(std::string_view word);
bool valid_identifier(std::string_view word);

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_IDENTIFIER_H_
