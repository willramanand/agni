#ifndef AGNI_SRC_SEMA_BODY_MATCH_INTERVALS_H_
#define AGNI_SRC_SEMA_BODY_MATCH_INTERVALS_H_

#include <cstddef>
#include <vector>

#include "model/WideConstant.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Source;
struct Type;
struct Program;
struct MatchValuePattern;

// Keep source positions even when the sweep sorts by value. Guards still
// validate the written range, but contribute no coverage or overlap.
class MatchIntervals {
 public:
  void Add(Source& source, const MatchValuePattern& pattern, Wide low,
           Wide high, size_t arm_index, bool guarded);
  void Check(const Program& program, Source& source, const Type& type,
             bool wildcard, Span span);

 private:
  struct Interval {
    Wide low, high;
    Span span;
    size_t arm;
  };
  std::vector<Interval> intervals_;
};

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_BODY_MATCH_INTERVALS_H_
