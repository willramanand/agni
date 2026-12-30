// Text-span helpers of src/resolution.cpp that have no LSP-reachable case of their own.
// module_declaration_path (r3c-bugs-1 carry): the declaration is the first token only; with
// none, a later identifier `module` (`s.module::x`) must not be taken as the declaration
// (import_insertion put the new import mid-body).
#include "source/Span.hpp"
#include "syntax/PathSpans.hpp"

#include <cstdio>
#include <string>
#include <vector>

namespace
{
auto Joined(const std::string& text, const std::vector<Agni::Span>& spans) -> std::string
{
    std::string out;
    for (const auto& span : spans)
    {
        out += (out.empty() ? "" : "::") + text.substr(span.m_Start, span.m_End - span.m_Start);
    }
    return out;
}
void Expect(const std::string& text, const std::string& expected, int& failures)
{
    const auto k_Got = Joined(text, Agni::ModuleDeclarationPath(text));
    if (k_Got != expected)
    {
        std::fprintf(stderr, "'%s': expected '%s', got '%s'\n", text.c_str(), expected.c_str(), k_Got.c_str());
        ++failures;
    }
}
} // namespace

auto main() -> int
{
    int failures = 0;
    Expect("module main;\nfn main() {}\n", "main", failures);
    Expect("// The module entry.\n/// doc\nmodule app::cli;\n", "app::cli", failures);
    Expect("fn main(): i32 {\n    let v = s.module::x;\n}\n", "", failures);
    Expect("\"module\" module x;", "", failures);
    Expect("fn main() {}\nmodule late;\n", "", failures); // not first: never the declaration
    Expect("", "", failures);
    if (failures == 0)
    {
        std::puts("resolution-spans: ok");
    }
    return failures == 0 ? 0 : 1;
}
