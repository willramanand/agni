#include "doc/Editor.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "doc/DocComment.hpp"

namespace Agni::Doc
{
namespace
{
auto Trim(std::string_view text) -> std::string_view
{
    const auto k_First = text.find_first_not_of(" \t\r\n");
    if (k_First == std::string_view::npos)
    {
        return {};
    }
    const auto k_Last = text.find_last_not_of(" \t\r\n");
    return text.substr(k_First, k_Last - k_First + 1);
}

// `{@link path label}` inner text (after `{@link`, before `}`) -> editor text.
auto LinkLabel(std::string_view inner) -> std::string
{
    inner = Trim(inner);
    const auto k_Split = inner.find_first_of(" \t");
    if (k_Split == std::string_view::npos)
    {
        return "`" + std::string(inner) + "`";
    }
    return std::string(Trim(inner.substr(k_Split)));
}

void Section(std::string& out, std::string_view title, const std::string& text)
{
    out += out.empty() ? "" : "\n\n";
    out += "**";
    out += title;
    out += "**";
    if (!text.empty())
    {
        out += ' ';
        out += text;
    }
}

void List(std::string& out, std::string_view title, const std::vector<std::string>& items)
{
    if (items.empty())
    {
        return;
    }
    Section(out, title, "");
    out += '\n';
    for (const auto& item : items)
    {
        out += "\n- ";
        out += item;
    }
}
} // namespace

auto LinkText(std::string_view body) -> std::string
{
    std::string out;
    bool fence = false;
    bool code = false;
    for (size_t line = 0; line <= body.size();)
    {
        const size_t k_End = std::min(body.find('\n', line), body.size());
        const auto k_Row = body.substr(line, k_End - line);
        const auto k_Stripped = Trim(k_Row);
        if (k_Stripped.starts_with("```"))
        {
            fence = !fence;
            code = false;
        }
        else if (k_Stripped.empty())
        {
            code = false;
        }
        const bool k_Live = !fence && !k_Stripped.starts_with("```");
        for (size_t at = 0; at < k_Row.size();)
        {
            const size_t k_Open = k_Live ? k_Row.find("{@link", at) : std::string_view::npos;
            if (k_Open == std::string_view::npos)
            {
                for (const char k_C : k_Row.substr(at))
                {
                    code = code != (k_Live && k_C == '`');
                }
                out += k_Row.substr(at);
                break;
            }
            for (const char k_C : k_Row.substr(at, k_Open - at))
            {
                code = code != (k_C == '`');
            }
            out += k_Row.substr(at, k_Open - at);
            const size_t k_Start = k_Open + 6;
            const size_t k_Close = k_Row.find('}', k_Start);
            const bool k_Spaced = k_Start < k_Row.size() && (k_Row[k_Start] == ' ' || k_Row[k_Start] == '\t');
            if (code || k_Close == std::string_view::npos || !k_Spaced)
            {
                out += "{@link";
                at = k_Start;
                continue;
            }
            out += LinkLabel(k_Row.substr(k_Start, k_Close - k_Start));
            at = k_Close + 1;
        }
        if (k_End < body.size())
        {
            out += '\n';
        }
        line = k_End + 1;
    }
    return out;
}

namespace
{
auto Blank(char c) -> bool
{
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}
auto Punct(char c) -> bool
{
    return std::ispunct(static_cast<unsigned char>(c)) != 0;
}

// Emphasis delimiter runs (`*` / `_`) outside code spans, paired by
// CommonMark's delimiter rules: a run opens when left-flanking and closes when
// right-flanking; `_` inside a word (snake_case) neither opens nor closes. A
// closer pairs with the nearest opener of its mark, two marks (strong) when
// both have two left, else one, and keeps pairing while marks remain (`***a*
// b**`); the rule of 3 refuses a pair when either run both opens and closes and
// the lengths sum to a multiple of 3 unless both are. Unpaired marks (`a * b`,
// `2*n`, the first `*` of `**a*`) stay literal (D340).
auto EmphasisMarks(const std::string& text) -> std::vector<bool>
{
    struct Run
    {
        size_t m_At, m_Size,
            m_Length; // remaining marks [at, at + size); `length` = the whole run
        char m_Mark;
        bool m_Both;
    };
    std::vector<bool> drop(text.size(), false);
    std::vector<Run> openers;
    bool code = false;
    for (size_t at = 0; at < text.size();)
    {
        const char k_C = text[at];
        if (k_C == '`')
        {
            code = !code;
        }
        if (code || (k_C != '*' && k_C != '_'))
        {
            ++at;
            continue;
        }
        size_t end = at;
        while (end < text.size() && text[end] == k_C)
        {
            ++end;
        }
        const char k_Before = at > 0 ? text[at - 1] : ' ';
        const char k_After = end < text.size() ? text[end] : ' ';
        const bool k_Left = !Blank(k_After) && (!Punct(k_After) || Blank(k_Before) || Punct(k_Before));
        const bool k_Right = !Blank(k_Before) && (!Punct(k_Before) || Blank(k_After) || Punct(k_After));
        const bool k_Opens = k_C == '*' ? k_Left : k_Left && (!k_Right || Punct(k_Before));
        const bool k_Closes = k_C == '*' ? k_Right : k_Right && (!k_Left || Punct(k_After));
        const size_t k_Length = end - at;
        size_t from = at;
        while (k_Closes && from < end)
        {
            size_t k = openers.size();
            while (k-- > 0)
            {
                const Run& o = openers[k];
                const bool k_Three = (o.m_Both || (k_Opens && k_Closes)) && (o.m_Length + k_Length) % 3 == 0 &&
                                     (o.m_Length % 3 != 0 || k_Length % 3 != 0);
                if (o.m_Mark == k_C && !k_Three)
                {
                    break;
                }
            }
            if (k == static_cast<size_t>(-1))
            {
                break;
            }
            Run& o = openers[k];
            const size_t k_Use = o.m_Size >= 2 && end - from >= 2 ? 2 : 1;
            o.m_Size -= k_Use;
            std::fill_n(drop.begin() + static_cast<std::ptrdiff_t>(o.m_At + o.m_Size), k_Use, true);
            std::fill_n(drop.begin() + static_cast<std::ptrdiff_t>(from), k_Use, true);
            from += k_Use;
            openers.resize(o.m_Size == 0 ? k : k + 1);
        }
        if (from < end && k_Opens)
        {
            openers.push_back({from, end - from, k_Length, k_C, k_Opens && k_Closes});
        }
        at = end;
    }
    return drop;
}
} // namespace

auto PlainText(std::string_view text) -> std::string
{
    const std::string k_Linked = LinkText(text);
    const std::vector<bool> k_Drop = EmphasisMarks(k_Linked);
    std::string out;
    bool code = false;
    size_t labelEnd = std::string::npos;
    size_t targetEnd = std::string::npos;
    for (size_t at = 0; at < k_Linked.size(); ++at)
    {
        const char k_C = k_Linked[at];
        if (at == labelEnd)
        { // `](target)` of a link whose label was just copied
            at = targetEnd;
            labelEnd = targetEnd = std::string::npos;
            continue;
        }
        if (k_C == '`')
        {
            code = !code;
            continue;
        }
        if (!code && k_Drop[at])
        {
            continue;
        }
        if (!code && k_C == '[' && labelEnd == std::string::npos)
        {
            const size_t k_Close = k_Linked.find(']', at + 1);
            if (k_Close != std::string::npos && k_Close + 1 < k_Linked.size() && k_Linked[k_Close + 1] == '(')
            {
                const size_t k_Paren = k_Linked.find(')', k_Close + 2);
                if (k_Paren != std::string::npos)
                {
                    labelEnd = k_Close;
                    targetEnd = k_Paren;
                    continue;
                }
            }
        }
        out += k_C == '\n' || k_C == '\r' ? ' ' : k_C;
    }
    return out;
}

auto TagLine(std::string_view text) -> std::string
{
    std::string folded;
    for (size_t line = 0; line <= text.size();)
    {
        const size_t k_End = std::min(text.find('\n', line), text.size());
        const auto k_Part = Trim(text.substr(line, k_End - line));
        if (!k_Part.empty())
        {
            folded += folded.empty() ? "" : " ";
            folded += k_Part;
        }
        line = k_End + 1;
    }
    return LinkText(folded);
}

auto EditorMarkdown(const DocComment& comment) -> std::string
{
    std::string out = LinkText(Trim(comment.m_Body));
    std::vector<std::string> params;
    std::vector<std::string> fails;
    std::vector<std::string> see;
    std::vector<std::string> examples;
    std::optional<std::string> returns;
    std::optional<std::string> panics;
    std::optional<std::string> deprecated;
    std::optional<std::string> since;
    const auto k_Entry = [](const DocTag& tag)
    {
        auto text = TagLine(tag.m_Text);
        if (tag.m_Argument.empty())
        {
            return text;
        }
        return "`" + tag.m_Argument + "`" + (text.empty() ? "" : " " + text);
    };
    for (const auto& tag : comment.m_Tags)
    {
        if (tag.m_Name == "param")
        {
            params.push_back(k_Entry(tag));
        }
        else if (tag.m_Name == "fails")
        {
            fails.push_back(k_Entry(tag));
        }
        else if (tag.m_Name == "see")
        {
            see.push_back(tag.m_Argument.find("://") != std::string::npos ? "<" + tag.m_Argument + ">"
                                                                          : "`" + tag.m_Argument + "`");
        }
        else if (tag.m_Name == "example")
        {
            examples.emplace_back(Trim(tag.m_Text));
        }
        else if (tag.m_Name == "returns")
        {
            returns = TagLine(tag.m_Text);
        }
        else if (tag.m_Name == "panics")
        {
            panics = TagLine(tag.m_Text);
        }
        else if (tag.m_Name == "deprecated")
        {
            deprecated = TagLine(tag.m_Text);
        }
        else if (tag.m_Name == "since")
        {
            since = TagLine(tag.m_Text);
        }
    }
    const auto k_Single = [&](std::string_view title, const std::optional<std::string>& text)
    {
        if (text)
        {
            Section(out, title, *text);
        }
    };
    List(out, "Parameters", params);
    k_Single("Returns", returns);
    List(out, "Fails", fails);
    k_Single("Panics", panics);
    k_Single("Deprecated", deprecated);
    k_Single("Since", since);
    if (!see.empty())
    {
        std::string joined;
        for (const auto& item : see)
        {
            joined += (joined.empty() ? "" : ", ") + item;
        }
        Section(out, "See", joined);
    }
    for (const auto& example : examples)
    {
        Section(out, "Example", "");
        if (!example.empty())
        {
            out += "\n\n";
            out += example;
        }
    }
    return out;
}

} // namespace Agni::Doc
