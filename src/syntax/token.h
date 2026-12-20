#ifndef AGNI_SRC_SYNTAX_TOKEN_H_
#define AGNI_SRC_SYNTAX_TOKEN_H_

#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Token {
  std::string text;
  Span span;
  enum Kind { kWord, kNumber, kFloatNumber, kSymbol, kEnd, kText, kChar } kind;
};

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_TOKEN_H_
