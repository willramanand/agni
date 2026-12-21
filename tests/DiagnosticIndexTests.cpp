// manual_link (D264, D275): the codeDescription target of a diagnostic code. A first chapter
// that shows the code under no `##` section links to the chapter file, not to `#code-index`
// (that anchor only exists in 13-diagnostics.md).
#include "DiagnosticIndex.hpp"

#include <cstdio>
#include <exception>
#include <string>

namespace
{
int g_Failures = 0;
void ExpectLink(const char* code, const std::string& expected)
{
    const auto k_Explanation = Agni::ExplainDiagnostic(code);
    const auto k_Link = k_Explanation ? Agni::ManualLink(*k_Explanation) : std::string("<unknown>");
    if (k_Link != expected)
    {
        std::fprintf(stderr, "%s: expected '%s', got '%s'\n", code, expected.c_str(), k_Link.c_str());
        ++g_Failures;
    }
}
} // namespace

auto main() -> int
{
    try
    {
        ExpectLink("E0005", "02-toolchain.md#watch-outs");       // documented under Watch-outs
        ExpectLink("E0212", "06-borrowing.md");                  // chapter without a section
        ExpectLink("E0003", "13-diagnostics.md#code-index");     // the index chapter without a section
        ExpectLink("E0001", "13-diagnostics.md#code-index");     // no chapter
        ExpectLink("E0004", "03-types.md#bool-and-comparisons"); // a chapter section
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "diagnostic-index-links: %s\n", error.what());
        return 1;
    }
    if (g_Failures == 0)
    {
        std::puts("diagnostic-index-links: ok");
    }
    return g_Failures == 0 ? 0 : 1;
}
