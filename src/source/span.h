#ifndef AGNI_SRC_SOURCE_SPAN_H_
#define AGNI_SRC_SOURCE_SPAN_H_

#include <cstddef>
#include <string>
#include <utility>

namespace crux {

// Half-open UTF-8 byte offsets into one source snapshot.
struct Span {
  std::size_t start = 0, end = 0;
};

// The same byte range with one-based line and Unicode scalar columns.
struct Location {
  std::string file;
  Span bytes;
  std::pair<std::size_t, std::size_t> start, end;
};

}  // namespace crux

#endif  // AGNI_SRC_SOURCE_SPAN_H_
