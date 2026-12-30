#include "lsp/Docs.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>

#include "doc/DocComment.hpp"
#include "doc/Editor.hpp"
#include "lsp/Bounds.hpp"
#include "source/Span.hpp"

namespace Agni::Lsp
{
namespace
{
// Annotation lines skipped between a doc block and its declaration: bounded
// work per request (a declaration under more stacked annotations shows no docs,
// never a wrong block).
constexpr size_t k_MaxAnnotationLines = 64;
} // namespace
auto Docs::LookupEntry(const std::string& text, Span declaration) -> const Docs::Entry&
{
    auto [lines, fresh] = m_Starts.try_emplace(&text);
    auto& begin = lines->second;
    if (fresh)
    {
        begin.push_back(0);
        for (size_t i = 0; i < text.size(); ++i)
        {
            if (text[i] == '\n')
            {
                begin.push_back(i + 1);
            }
        }
    }
    const auto k_Line = static_cast<size_t>(
        std::upper_bound(begin.begin(), begin.end(), std::min(declaration.m_Start, text.size())) - begin.begin() - 1);
    auto [at, inserted] = m_Found.try_emplace({&text, k_Line});
    if (!inserted)
    {
        return at->second;
    }
    // sv-std3: annotation lines (`@runtime::lang_item(..)`, `@target::os(..)`)
    // between the block and the declaration belong to the declaration; the block
    // sits above them.
    size_t anchor = k_Line;
    for (size_t skipped = 0; anchor > 0 && skipped < k_MaxAnnotationLines; ++skipped)
    {
        const std::string_view k_Content(text.data() + begin[anchor - 1], begin[anchor] - begin[anchor - 1]);
        const auto k_First = k_Content.find_first_not_of(" \t");
        if (k_First == std::string_view::npos || k_Content[k_First] != '@')
        {
            break;
        }
        --anchor;
    }
    // The `///` lines directly above, upward until a non-doc line or the byte
    // budget.
    size_t top = anchor;
    size_t bytes = 0;
    for (size_t above = anchor; above-- > 0 && bytes <= k_MaxCompletionDocBytes;)
    {
        const std::string_view k_Content(text.data() + begin[above], begin[above + 1] - begin[above]);
        const auto k_First = k_Content.find_first_not_of(" \t");
        // `////` is a plain comment (doc_comment.cpp), not documentation.
        if (k_First == std::string_view::npos || k_Content.substr(k_First, 3) != "///" ||
            k_Content.substr(k_First, 4) == "////")
        {
            break;
        }
        bytes += std::min(k_Content.size() - k_First, k_MaxCompletionDocBytes + 1);
        top = above;
    }
    auto& result = at->second;
    if (top == anchor)
    {
        return result;
    }
    // c-debt-batch8: the line scan caps the count, not the lines: one huge `///`
    // line would still be copied whole by parse_doc_comment. Parse a bounded copy
    // of the block with each line clipped to the budget (on a UTF-8 boundary), so
    // the lines below a huge one (`@param` tags) survive. The copy is at most ~2x
    // the budget; a clipped block always ends in "...". DocTag spans point into
    // the copy; no Docs consumer reads them.
    std::string block;
    bool cutBlock = false;
    for (size_t above = top; above < anchor; ++above)
    {
        std::string_view content(text.data() + begin[above], begin[above + 1] - begin[above]);
        content.remove_prefix(content.find_first_not_of(" \t"));
        while (!content.empty() && (content.back() == '\n' || content.back() == '\r'))
        {
            content.remove_suffix(1);
        }
        if (content.size() > k_MaxCompletionDocBytes + 1)
        {
            size_t cut = k_MaxCompletionDocBytes + 1;
            while (cut > 0 && (static_cast<unsigned char>(content[cut]) & 0xc0u) == 0x80u)
            {
                --cut;
            }
            content = content.substr(0, cut);
            cutBlock = true;
        }
        block += content;
        block += '\n';
    }
    result.m_Comment = Doc::ParseDocComment(block, {0, block.size()});
    result.m_Markdown = Doc::EditorMarkdown(result.m_Comment);
    if (cutBlock && result.m_Markdown.size() <= k_MaxCompletionDocBytes)
    {
        result.m_Markdown += "...";
    }
    else if (result.m_Markdown.size() > k_MaxCompletionDocBytes)
    {
        size_t cut = k_MaxCompletionDocBytes;
        while (cut > 0 && (static_cast<unsigned char>(result.m_Markdown[cut]) & 0xc0u) == 0x80u)
        {
            --cut;
        }
        result.m_Markdown.resize(cut);
        result.m_Markdown += "...";
    }
    return result;
}
} // namespace Agni::Lsp
