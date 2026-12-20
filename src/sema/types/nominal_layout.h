#ifndef AGNI_SRC_SEMA_TYPES_NOMINAL_LAYOUT_H_
#define AGNI_SRC_SEMA_TYPES_NOMINAL_LAYOUT_H_

#include <cstddef>
#include <set>
#include <string>
#include <utility>

#include "base/StringHash.hpp"
#include "model/StorageLayout.hpp"
#include "source/Span.hpp"

namespace Agni {

struct Program;
struct Source;
struct Type;

// A speculative body reads shared measurements but publishes only here.
// The worker owns this cache until its check completes.
struct WorkerLayouts {
  StringUnorderedMap<StorageLayout> layouts;
  StringUnorderedMap<size_t> depths;
};

using MeasuredLayout = std::pair<StorageLayout, size_t>;

// One nominal type's storage and aggregate depth, memoized in nominal_layouts /
// nominal_depths: the layouts pass and body-made instances
// (settle_pending_instances) share it, so both report a by-value cycle the same
// way. Owning indirection breaks recursion (`active` holds the types being
// measured).

MeasuredLayout MeasureLayout(Program& program, WorkerLayouts* worker,
                             std::set<std::string>& active, const Type& type,
                             Source& source, Span span);

}  // namespace Agni

#endif  // AGNI_SRC_SEMA_TYPES_NOMINAL_LAYOUT_H_
