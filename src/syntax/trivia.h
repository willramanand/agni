#ifndef AGNI_SRC_SYNTAX_TRIVIA_H_
#define AGNI_SRC_SYNTAX_TRIVIA_H_

#include "source/span.h"

namespace Agni {

struct Trivia {
  enum Kind { kWhitespace, kLineComment, kBlockComment, kByteOrderMark } kind;
  Span span;
};

}  // namespace Agni

#endif  // AGNI_SRC_SYNTAX_TRIVIA_H_
