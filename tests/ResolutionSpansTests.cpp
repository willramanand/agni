// Text-span helpers of src/resolution.cpp that have no LSP-reachable case of their own.
// module_declaration_path (r3c-bugs-1 carry): the declaration is the first token only; with
// none, a later identifier `module` (`s.module::x`) must not be taken as the declaration
// (import_insertion put the new import mid-body).
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

#include <cstdio>
#include <exception>
#include <string>
#include <vector>

namespace
{
int g_Failures = 0;
auto Joined(const std::string& text, const std::vector<Agni::Span>& spans) -> std::string
{
    std::string out;
    for (const auto& span : spans)
    {
        out += (out.empty() ? "" : "::") + text.substr(span.m_Start, span.m_End - span.m_Start);
    }
    return out;
}
void Expect(const std::string& text, const std::string& expected)
{
    const auto k_Got = Joined(text, Agni::ModuleDeclarationPath(text));
    if (k_Got != expected)
    {
        std::fprintf(stderr, "'%s': expected '%s', got '%s'\n", text.c_str(), expected.c_str(), k_Got.c_str());
        ++g_Failures;
    }
}
} // namespace

auto main() -> int
{
    try
    {
        Expect("module main;\nfn main() {}\n", "main");
        Expect("// The module entry.\n/// doc\nmodule app::cli;\n", "app::cli");
        Expect("fn main(): i32 {\n    let v = s.module::x;\n}\n", "");
        Expect("\"module\" module x;", "");
        Expect("fn main() {}\nmodule late;\n", ""); // not first: never the declaration
        Expect("", "");
    }
    catch (const std::exception& error)
    {
        std::fprintf(stderr, "resolution-spans: %s\n", error.what());
        return 1;
    }
    if (g_Failures == 0)
    {
        std::puts("resolution-spans: ok");
    }
    return g_Failures == 0 ? 0 : 1;
}
