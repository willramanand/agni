#include "partition/PanicGraph.hpp"

#include <cstdio>
#include <exception>
#include <stdexcept>
#include <string>
#include <unordered_map>

int main() try {
  Agni::PanicGraph graph;
  graph.AddModule(R"ir(define void @entry() {
  call void @cycle()
  call void @"generic$g123"()
}
define void @cycle() {
  call void @entry()
  call void @allocate()
}
define void @"generic$g123"() {
  call void @llvm.trap()
}
define void @allocate() {
  call ptr @crux_allocate()
}
define void @indirect() {
  call void %f()
}
)ir");
  const std::unordered_map<std::string, std::string> names{
      {"generic", "lib::generic"}};
  if (graph.ShortestPath("entry", names, {}) !=
      "entry -> cycle -> allocate -> crux_allocate (P0005 allocation "
      "failure)") {
    throw std::runtime_error("allocation path or cycle handling");
  }
  if (graph.ShortestPath("entry", names, {"crux_allocate"})) {
    throw std::runtime_error("allowlisted allocation or LLVM intrinsic");
  }
  // Repeated linkonce definitions add edges across codegen units. Prefer the
  // shortest path, preserve the first panic code and display generic names.
  graph.AddModule(R"ir(define void @"generic$g123"() {
  call void @crux_panic(ptr @.panic.P0001)
  call void @crux_panic(ptr @.panic.P0002)
}
)ir");
  if (graph.ShortestPath("entry", names, {}) !=
      "entry -> lib::generic -> crux_panic (P0001)") {
    throw std::runtime_error("cross-module panic path");
  }
  if (graph.ShortestPath("entry", names, {"lib::generic", "cycle"}) ||
      graph.ShortestPath("entry", names, {"entry"})) {
    throw std::runtime_error("allowlist failed to stop traversal");
  }
  if (graph.ShortestPath("indirect", names, {}) !=
      "indirect -> <call through a function pointer> (assumed to panic)") {
    throw std::runtime_error("indirect call");
  }
  return 0;
} catch (const std::exception& error) {
  std::fprintf(stderr, "%s\n", error.what());
  return 1;
}
