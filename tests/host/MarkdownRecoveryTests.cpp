#include "doc/markdown/Markdown.hpp"

#include <cstdio>
#include <string>
#include <string_view>

namespace
{
struct InvalidBlock
{
    std::string_view m_Block;
    std::string_view m_Error;
};

constexpr InvalidBlock k_InvalidBlocks[]{
    {"[<em>](missing.md)", "3: raw HTML is not supported"},
    {"## [bad](absent.md)", "3: dangling chapter link 'absent.md'"},
    {"# <em>", "3: more than one `#` title"},
    {"- good\n  - ![bad](#x)", "4: images are not supported"},
    {"> one\n> two `", "3: unbalanced inline code backtick"},
    {"| ok |\n|---|\n| a |\n| <em> |", "6: raw HTML is not supported"},
    {"| ok |\n|---|\n| [bad](absent.md) | b |", "5: table row has 2 cells, header has 1"},
    {"```agni\ntext", "3: unterminated code fence"},
    {std::string_view("a\0b `code`", 10), "3: NUL character in text"},
};

[[nodiscard]]
auto CheckFailures() -> bool
{
    crux::doc::MarkdownOptions options;
    options.require_title = true;
    options.known.insert("page.md");
    for (const auto& invalid : k_InvalidBlocks)
    {
        std::string text = "# A *title*\r\n\r\n";
        text += invalid.m_Block;
        text += "\n\n# another mistake";
        const auto k_Result = crux::doc::RenderMarkdown(text, options);
        if (k_Result.error != invalid.m_Error || !k_Result.title.empty() || !k_Result.html.empty())
        {
            std::fprintf(stderr, "Expected '%s', got '%s'\n", invalid.m_Error.data(),
                         k_Result.error ? k_Result.error->c_str() : k_Result.html.c_str());
            return false;
        }
    }
    const auto k_Untitled = crux::doc::RenderMarkdown("prelude", options);
    const auto k_BadBody = crux::doc::RenderMarkdown("prelude\n\n![x](#y)", options);
    const auto k_Recovered = crux::doc::RenderMarkdown("# A *title*\n\n[ok](page.md#one)", options);
    return k_Untitled.error == "1: no `#` title" && k_Untitled.html.empty() && k_Untitled.title.empty() &&
           k_BadBody.error == "3: images are not supported" && k_BadBody.html.empty() && k_BadBody.title.empty() &&
           !k_Recovered.error && k_Recovered.title == "A title" &&
           k_Recovered.html == "<h1 id=\"a-title\">A <em>title</em></h1>\n<p><a href=\"page.html#one\">ok</a></p>";
}
} // namespace

auto main() -> int
{
    if (!CheckFailures())
    {
        std::fputs("Markdown did not preserve the first failure or complete output.\n", stderr);
        return 1;
    }
    return 0;
}
