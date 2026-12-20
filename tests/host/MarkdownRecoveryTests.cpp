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
    Agni::Doc::MarkdownOptions options;
    options.m_RequireTitle = true;
    options.m_Known.insert("page.md");
    for (const auto& invalid : k_InvalidBlocks)
    {
        std::string text = "# A *title*\r\n\r\n";
        text += invalid.m_Block;
        text += "\n\n# another mistake";
        const auto k_Result = Agni::Doc::RenderMarkdown(text, options);
        if (k_Result.m_Error != invalid.m_Error || !k_Result.m_Title.empty() || !k_Result.m_Html.empty())
        {
            std::fprintf(stderr, "Expected '%.*s', got '%s'\n", static_cast<int>(invalid.m_Error.size()),
                         invalid.m_Error.data(),
                         k_Result.m_Error ? k_Result.m_Error->c_str() : k_Result.m_Html.c_str());
            return false;
        }
    }
    const auto k_Untitled = Agni::Doc::RenderMarkdown("prelude", options);
    const auto k_BadBody = Agni::Doc::RenderMarkdown("prelude\n\n![x](#y)", options);
    const auto k_Recovered = Agni::Doc::RenderMarkdown("# A *title*\n\n[ok](page.md#one)", options);
    return k_Untitled.m_Error == "1: no `#` title" && k_Untitled.m_Html.empty() && k_Untitled.m_Title.empty() &&
           k_BadBody.m_Error == "3: images are not supported" && k_BadBody.m_Html.empty() &&
           k_BadBody.m_Title.empty() && !k_Recovered.m_Error && k_Recovered.m_Title == "A title" &&
           k_Recovered.m_Html == "<h1 id=\"a-title\">A <em>title</em></h1>\n<p><a href=\"page.html#one\">ok</a></p>";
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
