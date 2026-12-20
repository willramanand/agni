#ifndef AGNI_SRC_SOURCE_BODY_SKIPS_H_
#define AGNI_SRC_SOURCE_BODY_SKIPS_H_

#include <vector>

#include "source/span.h"

namespace Agni {

struct Source;
// P2 b4 slice 2: the `{..}` fn bodies of an imported file the loader may leave
// unlexed (sorted, disjoint byte spans; empty = lex the whole file).
// src/model/body_summaries.h BodySummaries answers from the module summaries.
struct BodySkips {
  // Thread-safe: the loader's prefetch (P2 b3) asks from several worker threads
  // at once.
  virtual std::vector<Span> SkippedBodies(const Source& source) const = 0;
  // source is about to be destroyed (a prefetched file the import walk never
  // took).
  virtual void ForgetSource(const Source& source) const = 0;

 protected:
  ~BodySkips() = default;
};

}  // namespace Agni

#endif  // AGNI_SRC_SOURCE_BODY_SKIPS_H_
