#pragma once

#include <string>

#include "source/Span.hpp"

namespace Agni {

struct Token {
  std::string text;
  Span span;
  enum Kind { kWord, kNumber, kFloatNumber, kSymbol, kEnd, kText, kChar } kind;
};

}  // namespace Agni
