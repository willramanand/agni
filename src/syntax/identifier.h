#ifndef AGNI_SRC_SYNTAX_IDENTIFIER_H_
#define AGNI_SRC_SYNTAX_IDENTIFIER_H_

#include <string_view>

namespace Agni {

// The parser's reserved words (never identifiers), and whether `word` lexes as
// one identifier token that is not reserved (editor rename, D214).
bool ReservedWord(std::string_view word);
bool ValidIdentifier(std::string_view word);

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_IDENTIFIER_H_
