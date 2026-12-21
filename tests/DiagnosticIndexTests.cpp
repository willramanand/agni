// manual_link (D264, D275): the codeDescription target of a diagnostic code. A first chapter
// that shows the code under no `##` section links to the chapter file, not to `#code-index`
// (that anchor only exists in 13-diagnostics.md).
#include "DiagnosticIndex.hpp"

#include <cstdio>
#include <string>

namespace
{
void ExpectLink(int& failures, const char* code, const std::string& expected)
{
    const auto k_Explanation = Agni::ExplainDiagnostic(code);
    const auto k_Link = k_Explanation ? Agni::ManualLink(*k_Explanation) : std::string("<unknown>");
    if (k_Link != expected)
    {
        std::fprintf(stderr, "%s: expected '%s', got '%s'\n", code, expected.c_str(), k_Link.c_str());
        ++failures;
    }
}
} // namespace

auto main() -> int
{
    int failures = 0;
    ExpectLink(failures, "E0005", "02-toolchain.md#watch-outs");       // documented under Watch-outs
    ExpectLink(failures, "E0212", "06-borrowing.md");                  // chapter without a section
    ExpectLink(failures, "E0003", "13-diagnostics.md#code-index");     // the index chapter without a section
    ExpectLink(failures, "E0001", "13-diagnostics.md#code-index");     // no chapter
    ExpectLink(failures, "E0004", "03-types.md#bool-and-comparisons"); // a chapter section
    if (failures == 0)
    {
        std::puts("diagnostic-index-links: ok");
    }
    return failures == 0 ? 0 : 1;
}
