#pragma once

#include "source/Span.hpp"

namespace Agni {

struct Trivia {
  enum Kind { kWhitespace, kLineComment, kBlockComment, kByteOrderMark } kind;
  Span span;
};

}  // namespace Agni
