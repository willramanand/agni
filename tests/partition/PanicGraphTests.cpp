#include "partition/PanicGraph.hpp"

#include <cstdio>
#include <string>
#include <unordered_map>

namespace
{
auto Fail(const char* message) -> int
{
    std::fprintf(stderr, "%s\n", message);
    return 1;
}
} // namespace

auto main() -> int
{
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
  call ptr @agni_allocate()
}
define void @indirect() {
  call void %f()
}
)ir");
    const std::unordered_map<std::string, std::string> k_Names{{"generic", "lib::generic"}};
    if (graph.ShortestPath("entry", k_Names, {}) != "entry -> cycle -> allocate -> agni_allocate (P0005 allocation "
                                                    "failure)")
    {
        return Fail("allocation path or cycle handling");
    }
    if (graph.ShortestPath("entry", k_Names, {"agni_allocate"}))
    {
        return Fail("allowlisted allocation or LLVM intrinsic");
    }
    // Repeated linkonce definitions add edges across codegen units. Prefer the
    // shortest path, preserve the first panic code and display generic names.
    graph.AddModule(R"ir(define void @"generic$g123"() {
  call void @agni_panic(ptr @.panic.P0001)
  call void @agni_panic(ptr @.panic.P0002)
}
)ir");
    if (graph.ShortestPath("entry", k_Names, {}) != "entry -> lib::generic -> agni_panic (P0001)")
    {
        return Fail("cross-module panic path");
    }
    if (graph.ShortestPath("entry", k_Names, {"lib::generic", "cycle"}) ||
        graph.ShortestPath("entry", k_Names, {"entry"}))
    {
        return Fail("allowlist failed to stop traversal");
    }
    if (graph.ShortestPath("indirect", k_Names, {}) !=
        "indirect -> <call through a function pointer> (assumed to panic)")
    {
        return Fail("indirect call");
    }
    graph.AddModule(R"ir(define void @drop_linear() {
  call void @agni_panic(ptr @.panic.linear.0)
}
define void @align_check() {
  call void @agni_panic(ptr @.panic.P0008.alignment)
}
define void @plain_panic() {
  call void @agni_panic(ptr @msg)
}
define void @unknown_cat() {
  call void @agni_panic(ptr @.panic.custom.1)
}
define void @linear_prefixed() {
  call void @agni_panic(ptr @.panic.linear_extra)
}
)ir");
    if (graph.ShortestPath("drop_linear", k_Names, {}) != "drop_linear -> agni_panic (P0009)")
    {
        return Fail("linear field panic code");
    }
    if (graph.ShortestPath("align_check", k_Names, {}) != "align_check -> agni_panic (P0008)")
    {
        return Fail("dotted panic category");
    }
    if (graph.ShortestPath("plain_panic", k_Names, {}) != "plain_panic -> agni_panic (panic)")
    {
        return Fail("fallback panic code");
    }
    if (graph.ShortestPath("unknown_cat", k_Names, {}) != "unknown_cat -> agni_panic (custom)")
    {
        return Fail("unknown panic category");
    }
    if (graph.ShortestPath("linear_prefixed", k_Names, {}) != "linear_prefixed -> agni_panic (linear)")
    {
        return Fail("linear_extra must not map to P0009");
    }
    return 0;
}
