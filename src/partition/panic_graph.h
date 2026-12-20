#ifndef AGNI_SRC_PARTITION_PANIC_GRAPH_H_
#define AGNI_SRC_PARTITION_PANIC_GRAPH_H_

#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace crux {

// Parses only the text IR produced by the compiler. Multiple definitions of
// the same symbol (linkonce instances) contribute a union of their edges.
class PanicGraph {
 public:
  static constexpr std::string_view kAllocationSymbol = "crux_allocate";
  void AddModule(std::string_view text);

  // Breadth-first search in first-call order. Display names are also the
  // allowlist keys. Calls through pointers are conservatively considered sinks.
  std::optional<std::string> ShortestPath(
      const std::string& entry,
      const std::unordered_map<std::string, std::string>& display,
      const std::set<std::string>& allowed) const;

 private:
  std::unordered_map<std::string, std::vector<std::string>> calls_;
  std::unordered_map<std::string, std::string> panic_codes_;
};

}  // namespace crux

#endif  // AGNI_SRC_PARTITION_PANIC_GRAPH_H_
