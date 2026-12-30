// H1 debug-info unit checks (history.md#debug-sanitizers): `RemapSourcePath` (D294: last matching flag
// wins, component boundary, Windows separators + case). Prints "ok ..." and exits 0, or the failure
// and exits 1.
#include "lowering/SourcePaths.hpp"

#include <iostream>
#include <string>
#include <utility>
#include <vector>

namespace
{
using Remap = std::vector<std::pair<std::string, std::string>>;
auto Run() -> int
{
    int failures = 0;
    const auto k_Expect = [&](const std::string& what, const std::string& got, const std::string& want)
    {
        if (got != want)
        {
            std::cerr << "FAIL " << what << ": got '" << got << "' want '" << want << "'\n";
            ++failures;
        }
        else
        {
            std::cout << "ok " << what << "\n";
        }
    };
    using Agni::RemapSourcePath;
    k_Expect("no flags", RemapSourcePath("/src/a.agni", {}), "/src/a.agni");
    k_Expect("prefix", RemapSourcePath("/src/a.agni", Remap{{"/src", "/r"}}), "/r/a.agni");
    k_Expect("whole path", RemapSourcePath("/src", Remap{{"/src", "/r"}}), "/r");
    k_Expect("trailing separator", RemapSourcePath("/src/a.agni", Remap{{"/src/", "R/"}}), "R/a.agni");
    // Component boundary: `/src` must not match `/srcx/a.agni`.
    k_Expect("boundary", RemapSourcePath("/srcx/a.agni", Remap{{"/src", "/r"}}), "/srcx/a.agni");
    // Last matching flag wins (GCC / Clang), also when the earlier one is longer.
    k_Expect("last wins", RemapSourcePath("/src/sub/a.agni", Remap{{"/src/sub", "S"}, {"/src", "R"}}), "R/sub/a.agni");
    k_Expect("last match skips non-matching", RemapSourcePath("/src/a.agni", Remap{{"/src", "R"}, {"/other", "O"}}),
             "R/a.agni");
    k_Expect("empty from ignored", RemapSourcePath("/src/a.agni", Remap{{"", "X"}}), "/src/a.agni");
#ifdef _WIN32
    k_Expect("win separators", RemapSourcePath("C:\\repos\\p\\a.agni", Remap{{"C:/repos", "R"}}), "R\\p\\a.agni");
    k_Expect("win case", RemapSourcePath("c:\\Repos\\p\\a.agni", Remap{{"C:\\repos", "R"}}), "R\\p\\a.agni");
    k_Expect("win boundary", RemapSourcePath("C:\\repos2\\a.agni", Remap{{"C:\\repos", "R"}}), "C:\\repos2\\a.agni");
#else
    k_Expect("posix case-sensitive", RemapSourcePath("/Src/a.agni", Remap{{"/src", "R"}}), "/Src/a.agni");
    k_Expect("posix backslash literal", RemapSourcePath("/src\\a.agni", Remap{{"/src", "R"}}), "/src\\a.agni");
#endif
    return failures == 0 ? 0 : 1;
}
} // namespace

auto main() -> int
{
    return Run();
}
