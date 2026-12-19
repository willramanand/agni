#ifndef AGNI_SRC_SYNTAX_TRIVIA_H_
#define AGNI_SRC_SYNTAX_TRIVIA_H_

#include "source/span.h"

namespace crux {

struct Trivia {
  enum Kind { Whitespace, LineComment, BlockComment, ByteOrderMark } kind;
  Span span;
};

}  // namespace crux

#endif  // AGNI_SRC_SYNTAX_TRIVIA_H_
