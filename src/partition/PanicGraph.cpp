#include "partition/PanicGraph.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <deque>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni {

namespace {
// The runtime callees that end the process (D1005): `crux_panic` (every check,
// trap and `panic`) and `crux_allocate` (allocation failure, P0005). Other
// runtime and `extern C` callees have no Agni body and are taken as returning
// (D1006).
constexpr std::string_view kPanicSymbol = "crux_panic";
// The graph node for a call through a function pointer (`call ... %reg(`): any
// target, so assumed to panic (D1007); never a function name (no `<` in a
// symbol).
constexpr std::string_view kIndirectNode = "<call through a function pointer>";

bool SymbolChar(char c) {
  const auto u = static_cast<unsigned char>(c);
  return std::isalnum(u) || c == '$' || c == '.' || c == '_' || c == '-';
}

// The callee of the call at `line[at..]`: `@name` / `@"name"` before `(`, the
// indirect node for
// `%reg(`, nullopt for an intrinsic or an unrecognized shape. Skips the result
// type (which may hold `%` / `@`-free literal structs and named types not
// followed by `(`).
std::optional<std::string> CalleeAt(std::string_view line, size_t at) {
  for (; at < line.size(); ++at) {
    const char sigil = line[at];
    if (sigil != '@' && sigil != '%') {
      continue;
    }
    size_t end = at + 1;
    std::string name;
    if (end < line.size() && line[end] == '"') {
      const auto close = line.find('"', end + 1);
      if (close == std::string_view::npos) {
        return std::nullopt;
      }
      name = std::string(line.substr(end + 1, close - end - 1));
      end = close + 1;
    } else {
      while (end < line.size() && SymbolChar(line[end])) {
        ++end;
      }
      name = std::string(line.substr(at + 1, end - at - 1));
    }
    if (end >= line.size() || line[end] != '(') {
      at = end - 1;  // a type name or operand: keep looking
      continue;
    }
    if (sigil == '%') {
      return std::string(kIndirectNode);
    }
    if (name.starts_with("llvm.")) {
      return std::nullopt;
    }
    return name;
  }
  return std::nullopt;
}

// The `define`d function's symbol on a `define ... @name(` line.
std::optional<std::string> DefinedSymbol(std::string_view line) {
  const auto at = line.find('@');
  if (at == std::string_view::npos) {
    return std::nullopt;
  }
  auto name = CalleeAt(line, at);
  if (!name || *name == kIndirectNode) {
    return std::nullopt;
  }
  return name;
}

// The panic code a `crux_panic` call passes (`@.panic.P0001`), else "panic".
std::string PanicCode(std::string_view line) {
  const auto at = line.find("@.panic.");
  if (at == std::string_view::npos) {
    return "panic";
  }
  size_t end = at + 8;
  while (end < line.size() &&
         std::isalnum(static_cast<unsigned char>(line[end]))) {
    ++end;
  }
  return std::string(line.substr(at + 8, end - at - 8));
}
}  // namespace

void PanicGraph::AddModule(std::string_view text) {
  std::vector<std::string>* body = nullptr;
  std::string current;
  std::set<std::string> seen;
  size_t start = 0;
  while (start < text.size()) {
    auto end = text.find('\n', start);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    const auto line = text.substr(start, end - start);
    start = end + 1;
    if (line.starts_with("define ")) {
      const auto name = DefinedSymbol(line);
      body = name ? &calls_[*name] : nullptr;
      current = name ? *name : std::string();
      seen.clear();
      if (body) {
        seen.insert(body->begin(), body->end());
      }
      continue;
    }
    if (line == "}") {
      body = nullptr;
      continue;
    }
    if (!body) {
      continue;
    }
    const auto call = line.find("call ");
    if (call == std::string_view::npos ||
        (call > 0 && line[call - 1] != ' ' && line[call - 1] != '\t')) {
      continue;
    }
    const auto callee = CalleeAt(line, call + 5);
    if (!callee) {
      continue;
    }
    if (*callee == kPanicSymbol && !panic_codes_.contains(current)) {
      panic_codes_.emplace(current, PanicCode(line));
    }
    if (seen.insert(*callee).second) {
      body->push_back(*callee);
    }
  }
}

std::optional<std::string> PanicGraph::ShortestPath(
    const std::string& entry,
    const std::unordered_map<std::string, std::string>& display,
    const std::set<std::string>& allowed) const {
  const auto name_of = [&](const std::string& symbol) -> std::string {
    if (const auto found = display.find(symbol); found != display.end()) {
      return found->second;
    }
    if (const auto generic = symbol.rfind("$g"); generic != std::string::npos) {
      if (const auto found = display.find(symbol.substr(0, generic));
          found != display.end()) {
        return found->second;
      }
    }
    return symbol;
  };
  const auto sink = [&](const std::string& node) -> std::optional<std::string> {
    if (node == kPanicSymbol) {
      return std::string(kPanicSymbol);
    }
    if (node == kAllocationSymbol &&
        !allowed.contains(std::string(kAllocationSymbol))) {
      return std::string(kAllocationSymbol) + " (P0005 allocation failure)";
    }
    if (node == kIndirectNode) {
      return std::string(kIndirectNode) + " (assumed to panic)";
    }
    return std::nullopt;
  };
  if (allowed.contains(name_of(entry))) {
    return std::nullopt;
  }
  // Breadth-first: the reported chain is a shortest one.
  std::unordered_map<std::string, std::string> parent{{entry, ""}};
  std::deque<std::string> queue{entry};
  std::optional<std::pair<std::string, std::string>>
      hit;  // (caller, sink text)
  while (!queue.empty() && !hit) {
    const auto node = queue.front();
    queue.pop_front();
    const auto calls = calls_.find(node);
    if (calls == calls_.end()) {
      continue;  // no Crux body: runtime / extern C (D1006)
    }
    for (const auto& callee : calls->second) {
      if (auto text = sink(callee)) {
        if (callee == kPanicSymbol) {
          *text += " (" + panic_codes_.at(node) + ")";
        }
        hit.emplace(node, *text);
        break;
      }
      if (!parent.contains(callee) && !allowed.contains(name_of(callee))) {
        parent.emplace(callee, node);
        queue.push_back(callee);
      }
    }
  }
  if (!hit) {
    return std::nullopt;
  }
  std::vector<std::string> chain{hit->second};
  for (auto node = hit->first; !node.empty(); node = parent[node]) {
    chain.push_back(name_of(node));
  }
  std::reverse(chain.begin(), chain.end());
  std::string path;
  for (const auto& step : chain) {
    path += (path.empty() ? "" : " -> ") + step;
  }

  return path;
}

}  // namespace Agni
