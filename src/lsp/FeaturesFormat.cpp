// textDocument/formatting and textDocument/rangeFormatting.
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "lsp/Documents.hpp"
#include "lsp/Positions.hpp"
#include "lsp/Protocol.hpp"
#include "lsp/Server.hpp"
#include "protocol/Json.hpp"

namespace Agni::Lsp
{
using Agni::Protocol::Json;
auto Server::Formatting(const Document& document) -> Json
{
    auto result = Formatted(document);
    if (!result || *result == document.m_Text)
    {
        return Json::Array();
    }
    const LineIndex k_Lines(document.m_Text);
    return Json::Array().Push(Json::Object()
                                  .Set("range", k_Lines.Range({0, document.m_Text.size()}, m_Utf8))
                                  .Set("newText", Json::String(*result)));
}
auto Server::SplitLines(const std::string& text) -> std::vector<std::string>
{
    std::vector<std::string> result;
    size_t start = 0;
    while (start <= text.size())
    {
        const auto k_End = text.find('\n', start);
        if (k_End == std::string::npos)
        {
            result.push_back(text.substr(start));
            break;
        }
        result.push_back(text.substr(start, k_End - start + 1));
        start = k_End + 1;
    }
    return result;
}
auto Server::RangeFormatting(const Document& document, const Json& params) -> Json
{
    const auto* range = params.Get("range");
    if (!range)
    {
        return Json::Array();
    }
    auto result = Formatted(document);
    if (!result || *result == document.m_Text)
    {
        return Json::Array();
    }
    // The whole document is formatted once; the edit is accepted only when every
    // changed line lies inside the requested range.
    const auto k_Before = SplitLines(document.m_Text);
    const auto k_After = SplitLines(*result);
    size_t prefix = 0;
    while (prefix < k_Before.size() && prefix < k_After.size() && k_Before[prefix] == k_After[prefix])
    {
        ++prefix;
    }
    size_t suffix = 0;
    while (suffix < k_Before.size() - prefix && suffix < k_After.size() - prefix &&
           k_Before[k_Before.size() - 1 - suffix] == k_After[k_After.size() - 1 - suffix])
    {
        ++suffix;
    }
    const LineIndex k_Lines(document.m_Text);
    const auto k_First = k_Lines.Offset(range->Get("start"), m_Utf8);
    const auto k_Last = k_Lines.Offset(range->Get("end"), m_Utf8);
    size_t changedStart = 0;
    for (size_t i = 0; i < prefix; ++i)
    {
        changedStart += k_Before[i].size();
    }
    size_t changedEnd = document.m_Text.size();
    for (size_t i = 0; i < suffix; ++i)
    {
        changedEnd -= k_Before[k_Before.size() - 1 - i].size();
    }
    const auto k_AllowedEnd = [&](size_t offset)
    {
        const auto k_End = offset + LineRest(document.m_Text, offset);
        return k_End < document.m_Text.size() ? k_End + 1 : k_End;
    };
    if (!k_First || !k_Last || changedStart < LineStart(document.m_Text, *k_First) ||
        changedEnd > k_AllowedEnd(*k_Last))
    {
        ShowMessage(3, "Agni range formatting would change lines outside the selection; "
                       "use document formatting");
        return Json::Array();
    }
    std::string replacement;
    for (size_t i = prefix; i < k_After.size() - suffix; ++i)
    {
        replacement += k_After[i];
    }
    return Json::Array().Push(Json::Object()
                                  .Set("range", k_Lines.Range({changedStart, changedEnd}, m_Utf8))
                                  .Set("newText", Json::String(replacement)));
}
auto Server::LineStart(const std::string& text, size_t offset) -> size_t
{
    while (offset > 0 && text[offset - 1] != '\n')
    {
        --offset;
    }
    return offset;
}
auto Server::LineRest(const std::string& text, size_t offset) -> size_t
{
    const auto k_End = text.find('\n', offset);
    return (k_End == std::string::npos ? text.size() : k_End) - offset;
}
} // namespace Agni::Lsp
