#ifndef AGNI_SRC_SYNTAX_TOKEN_H_
#define AGNI_SRC_SYNTAX_TOKEN_H_

#include <string>

#include "source/span.h"

namespace crux {

struct Token {
  std::string text;
  Span span;
  enum Kind { Word, Number, FloatNumber, Symbol, End, Text, Char } kind;
};

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_TOKEN_H_
