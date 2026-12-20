#include "syntax/PathSpans.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <vector>

#include "source/Span.hpp"

namespace Agni
{
namespace
{
auto IdentifierStart(char c) -> bool
{
    const auto k_Byte = static_cast<unsigned char>(c);
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || k_Byte >= 0x80;
}
auto IdentifierPart(char c) -> bool
{
    return IdentifierStart(c) || (c >= '0' && c <= '9');
}
auto IdentifierEnd(const std::string& text, size_t at, size_t end) -> size_t
{
    while (at < end && IdentifierPart(text[at]))
    {
        ++at;
    }
    return at;
}
} // namespace

auto SkipPathTrivia(const std::string& text, size_t at, size_t end) -> size_t
{
    while (at < end)
    {
        const char k_C = text[at];
        if (k_C == ' ' || k_C == '\t' || k_C == '\r' || k_C == '\n')
        {
            ++at;
        }
        else if (k_C == '/' && at + 1 < end && text[at + 1] == '/')
        {
            while (at < end && text[at] != '\n')
            {
                ++at;
            }
        }
        else if (k_C == '/' && at + 1 < end && text[at + 1] == '*')
        {
            at += 2;
            while (at + 1 < end && !(text[at] == '*' && text[at + 1] == '/'))
            {
                ++at;
            }
            at = std::min(end, at + 2);
        }
        else
        {
            break;
        }
    }
    return at;
}

auto PathSpans(const std::string& text, size_t start, size_t end) -> std::vector<Span>
{
    std::vector<Span> result;
    end = std::min(end, text.size());
    auto at = SkipPathTrivia(text, start, end);
    if (at < end && text[at] == '.')
    {
        at = SkipPathTrivia(text, at + 1, end);
    }
    while (at < end && IdentifierStart(text[at]))
    {
        const auto k_Finish = IdentifierEnd(text, at, end);
        result.push_back({at, k_Finish});
        at = SkipPathTrivia(text, k_Finish, end);
        if (at + 1 < end && text[at] == ':' && text[at + 1] == ':')
        {
            at = SkipPathTrivia(text, at + 2, end);
        }
        else if (at < end && text[at] == '.' && (at + 1 >= end || text[at + 1] != '.'))
        {
            at = SkipPathTrivia(text, at + 1, end);
        }
        else
        {
            break;
        }
    }
    return result;
}
auto KeywordPath(const std::string& text, Span within, const std::string& keyword) -> std::vector<Span>
{
    const auto k_KeywordAt = IdentifierSpan(text, within, keyword);
    if (k_KeywordAt.m_End == 0)
    {
        return {};
    }
    return PathSpans(text, k_KeywordAt.m_End, within.m_End);
}
auto ModuleDeclarationPath(const std::string& text) -> std::vector<Span>
{
    // Match Lex() at the start of a UTF-8 file, including the original byte
    // offsets.
    const auto k_First = SkipPathTrivia(text, text.starts_with("\xef\xbb\xbf") ? 3 : 0, text.size());
    const auto k_KeywordAt = IdentifierSpan(text, {k_First, text.size()}, "module");
    if (k_KeywordAt.m_End == 0 || k_KeywordAt.m_Start != k_First)
    {
        return {};
    }
    return PathSpans(text, k_KeywordAt.m_End, text.size());
}
auto IdentifierSpan(const std::string& text, Span within, const std::string& name) -> Span
{
    const auto k_End = std::min(within.m_End, text.size());
    auto at = within.m_Start;
    while (at < k_End)
    {
        at = SkipPathTrivia(text, at, k_End);
        if (at >= k_End)
        {
            break;
        }
        const char k_C = text[at];
        if (k_C == '"')
        {
            ++at;
            while (at < k_End && text[at] != '"')
            {
                at += text[at] == '\\' ? 2 : 1;
            }
            ++at;
        }
        else if (IdentifierStart(k_C))
        {
            const auto k_Finish = IdentifierEnd(text, at, k_End);
            if (text.compare(at, k_Finish - at, name) == 0 && k_Finish - at == name.size())
            {
                return {at, k_Finish};
            }
            at = k_Finish;
        }
        else if (k_C >= '0' && k_C <= '9')
        {
            at = IdentifierEnd(text, at, k_End);
        }
        else
        {
            ++at;
        }
    }
    return {};
}
auto IdentifierBefore(const std::string& text, size_t before, char separator) -> Span
{
    auto at = std::min(before, text.size());
    const auto k_Back = [&]
    {
        while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t' || text[at - 1] == '\r' || text[at - 1] == '\n'))
        {
            --at;
        }
    };
    k_Back();
    if (at == 0 || text[at - 1] != separator)
    {
        return {};
    }
    --at;
    k_Back();
    const auto k_Finish = at;
    while (at > 0 && IdentifierPart(text[at - 1]))
    {
        --at;
    }
    if (at == k_Finish || !IdentifierStart(text[at]))
    {
        return {};
    }
    return {at, k_Finish};
}
auto MemberAfter(const std::string& text, size_t after) -> Span
{
    auto at = SkipPathTrivia(text, after, text.size());
    if (at >= text.size() || text[at] != '.')
    {
        return {};
    }
    at = SkipPathTrivia(text, at + 1, text.size());
    if (at >= text.size() || !IdentifierStart(text[at]))
    {
        return {};
    }
    return {at, IdentifierEnd(text, at, text.size())};
}

} // namespace Agni
