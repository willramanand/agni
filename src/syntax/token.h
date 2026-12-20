#ifndef AGNI_SRC_SYNTAX_TOKEN_H_
#define AGNI_SRC_SYNTAX_TOKEN_H_

#include <string>

#include "source/span.h"

namespace crux {

struct Token {
  std::string text;
  Span span;
  enum Kind { kWord, kNumber, kFloatNumber, kSymbol, kEnd, kText, kChar } kind;
};

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_TOKEN_H_
