// Static stabbing index: intervals sorted by start plus a max-end segment tree.
// A query takes the prefix whose start <= offset and descends only into ranges
// whose largest end reaches it.
#include "lsp/IntervalIndex.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>
#include <vector>

namespace Agni::lsp {
IntervalIndex::IntervalIndex(std::vector<Entry> entries)
    : sorted_(std::move(entries)) {
  std::sort(sorted_.begin(), sorted_.end(), [](const Entry& a, const Entry& b) {
    return a.start != b.start ? a.start < b.start : a.id < b.id;
  });
  leaves_ = 1;
  while (leaves_ < sorted_.size()) {
    leaves_ *= 2;
  }
  max_end_.assign(2 * leaves_, 0);
  for (size_t i = 0; i < sorted_.size(); ++i) {
    max_end_[leaves_ + i] = sorted_[i].end;
  }
  for (size_t node = leaves_ - 1; node >= 1; --node) {
    max_end_[node] = std::max(max_end_[2 * node], max_end_[2 * node + 1]);
  }
}
void IntervalIndex::Collect(size_t node, size_t low, size_t high, size_t limit,
                            size_t offset, std::vector<size_t>& out) const {
  // Node covers sorted[low, high); only [0, limit) can start at or before the
  // offset.
  if (low >= limit || max_end_[node] < offset) {
    return;
  }
  if (high - low == 1) {
    out.push_back(sorted_[low].id);
    return;
  }
  const size_t middle = low + (high - low) / 2;
  Collect(2 * node, low, middle, limit, offset, out);
  Collect(2 * node + 1, middle, high, limit, offset, out);
}
std::vector<size_t> IntervalIndex::Containing(size_t offset) const {
  std::vector<size_t> out;
  if (sorted_.empty()) {
    return out;
  }
  const auto limit = static_cast<size_t>(
      std::upper_bound(sorted_.begin(), sorted_.end(), offset,
                       [](size_t value, const Entry& entry) {
                         return value < entry.start;
                       }) -
      sorted_.begin());
  Collect(1, 0, leaves_, limit, offset, out);
  std::sort(out.begin(), out.end());
  return out;
}
}  // namespace Agni::lsp
