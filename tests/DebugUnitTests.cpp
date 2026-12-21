// H1 debug-info unit checks (history.md#debug-sanitizers): `RemapSourcePath` (D294: last matching flag
// wins, component boundary, Windows separators + case). Prints "ok ..." and exits 0, or the failure
// and exits 1.
#include "lowering/SourcePaths.hpp"

#include <cstdio>
#include <exception>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace
{
int g_Failures = 0;
void Expect(const std::string& what, const std::string& got, const std::string& want)
{
    if (got != want)
    {
        std::cerr << "FAIL " << what << ": got '" << got << "' want '" << want << "'\n";
        ++g_Failures;
    }
    else
    {
        std::cout << "ok " << what << "\n";
    }
}
using Remap = std::vector<std::pair<std::string, std::string>>;
auto Run() -> int
{
    using Agni::RemapSourcePath;
    Expect("no flags", RemapSourcePath("/src/a.agni", {}), "/src/a.agni");
    Expect("prefix", RemapSourcePath("/src/a.agni", Remap{{"/src", "/r"}}), "/r/a.agni");
    Expect("whole path", RemapSourcePath("/src", Remap{{"/src", "/r"}}), "/r");
    Expect("trailing separator", RemapSourcePath("/src/a.agni", Remap{{"/src/", "R/"}}), "R/a.agni");
    // Component boundary: `/src` must not match `/srcx/a.agni`.
    Expect("boundary", RemapSourcePath("/srcx/a.agni", Remap{{"/src", "/r"}}), "/srcx/a.agni");
    // Last matching flag wins (GCC / Clang), also when the earlier one is longer.
    Expect("last wins", RemapSourcePath("/src/sub/a.agni", Remap{{"/src/sub", "S"}, {"/src", "R"}}), "R/sub/a.agni");
    Expect("last match skips non-matching", RemapSourcePath("/src/a.agni", Remap{{"/src", "R"}, {"/other", "O"}}),
           "R/a.agni");
    Expect("empty from ignored", RemapSourcePath("/src/a.agni", Remap{{"", "X"}}), "/src/a.agni");
#ifdef _WIN32
    Expect("win separators", RemapSourcePath("C:\\repos\\p\\a.agni", Remap{{"C:/repos", "R"}}), "R\\p\\a.agni");
    Expect("win case", RemapSourcePath("c:\\Repos\\p\\a.agni", Remap{{"C:\\repos", "R"}}), "R\\p\\a.agni");
    Expect("win boundary", RemapSourcePath("C:\\repos2\\a.agni", Remap{{"C:\\repos", "R"}}), "C:\\repos2\\a.agni");
#else
    expect("posix case-sensitive", RemapSourcePath("/Src/a.agni", Remap{{"/src", "R"}}), "/Src/a.agni");
    expect("posix backslash literal", RemapSourcePath("/src\\a.agni", Remap{{"/src", "R"}}), "/src\\a.agni");
#endif
    return g_Failures == 0 ? 0 : 1;
}
} // namespace

// A throw (iostream, allocation) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
auto main() -> int
{
    try
    {
        return Run();
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "crux-debug-unit: %s\n", error.what());
    }
    catch (...)
    {
        std::fprintf(stderr, "crux-debug-unit: unknown exception\n");
    }
    return 2;
}
