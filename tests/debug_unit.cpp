// H1 debug-info unit checks (history.md#debug-sanitizers): `remap_path` (D294: last matching flag
// wins, component boundary, Windows separators + case). Prints "ok ..." and exits 0, or the failure
// and exits 1.
#include "lowering/api/options.h"

#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace {
int failures = 0;
void expect(const std::string& what, const std::string& got, const std::string& want) {
    if (got != want) {
        std::cerr << "FAIL " << what << ": got '" << got << "' want '" << want << "'\n";
        ++failures;
    } else {
        std::cout << "ok " << what << "\n";
    }
}
using Remap = std::vector<std::pair<std::string, std::string>>;
int run() {
    using crux::remap_path;
    expect("no flags", remap_path("/src/a.agni", {}), "/src/a.agni");
    expect("prefix", remap_path("/src/a.agni", Remap{{"/src", "/r"}}), "/r/a.agni");
    expect("whole path", remap_path("/src", Remap{{"/src", "/r"}}), "/r");
    expect("trailing separator", remap_path("/src/a.agni", Remap{{"/src/", "R/"}}), "R/a.agni");
    // Component boundary: `/src` must not match `/srcx/a.agni`.
    expect("boundary", remap_path("/srcx/a.agni", Remap{{"/src", "/r"}}), "/srcx/a.agni");
    // Last matching flag wins (GCC / Clang), also when the earlier one is longer.
    expect("last wins", remap_path("/src/sub/a.agni", Remap{{"/src/sub", "S"}, {"/src", "R"}}),
           "R/sub/a.agni");
    expect("last match skips non-matching",
           remap_path("/src/a.agni", Remap{{"/src", "R"}, {"/other", "O"}}), "R/a.agni");
    expect("empty from ignored", remap_path("/src/a.agni", Remap{{"", "X"}}), "/src/a.agni");
#ifdef _WIN32
    expect("win separators", remap_path("C:\\repos\\p\\a.agni", Remap{{"C:/repos", "R"}}),
           "R\\p\\a.agni");
    expect("win case", remap_path("c:\\Repos\\p\\a.agni", Remap{{"C:\\repos", "R"}}),
           "R\\p\\a.agni");
    expect("win boundary", remap_path("C:\\repos2\\a.agni", Remap{{"C:\\repos", "R"}}),
           "C:\\repos2\\a.agni");
#else
    expect("posix case-sensitive", remap_path("/Src/a.agni", Remap{{"/src", "R"}}), "/Src/a.agni");
    expect("posix backslash literal", remap_path("/src\\a.agni", Remap{{"/src", "R"}}),
           "/src\\a.agni");
#endif
    return failures == 0 ? 0 : 1;
}
} // namespace

// A throw (iostream, allocation) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
int main() {
    try {
        return run();
    } catch (const std::exception& error) {
        std::fprintf(stderr, "crux-debug-unit: %s\n", error.what());
    } catch (...) {
        std::fprintf(stderr, "crux-debug-unit: unknown exception\n");
    }
    return 2;
}
