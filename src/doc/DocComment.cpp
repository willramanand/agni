#include "doc/DocComment.hpp"

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "diagnostics/Diagnostic.hpp"
#include "model/Declarations.hpp"
#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni::Doc
{
namespace
{

auto IsDocLine(const std::string& text, const Trivia& trivia) -> bool
{
    if (trivia.m_Kind != Trivia::Kind::LineComment)
    {
        return false;
    }
    const std::string_view k_Line(text.data() + trivia.m_Span.m_Start, trivia.m_Span.m_End - trivia.m_Span.m_Start);
    return k_Line.starts_with("///") && !k_Line.starts_with("////");
}

// Only spaces / tabs between the line start and `at`: a `///` after code on its
// line is a trailing comment, never the start of a block (it would document the
// next line's item). A UTF-8 byte order mark at the file start is not code:
// `\xEF\xBB\xBF/// x` on line 1 starts a block.
auto StartsLine(const std::string& text, size_t at) -> bool
{
    while (at > 0 && (text[at - 1] == ' ' || text[at - 1] == '\t'))
    {
        --at;
    }
    return at == 0 || text[at - 1] == '\n' || (at == 3 && text.starts_with("\xEF\xBB\xBF"));
}

auto Newlines(const std::string& text, Span span) -> size_t
{
    return static_cast<size_t>(std::count(text.begin() + static_cast<std::ptrdiff_t>(span.m_Start),
                                          text.begin() + static_cast<std::ptrdiff_t>(span.m_End), '\n'));
}

auto TrimRight(std::string_view text) -> std::string_view
{
    while (!text.empty() && (text.back() == '\r' || text.back() == ' ' || text.back() == '\t'))
    {
        text.remove_suffix(1);
    }
    return text;
}

auto TrimLeft(std::string_view text) -> std::string_view
{
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
    {
        text.remove_prefix(1);
    }
    return text;
}

// Joins lines and drops leading / trailing blank lines.
auto Join(const std::vector<std::string_view>& lines) -> std::string
{
    size_t first = 0;
    size_t last = lines.size();
    while (first < last && TrimLeft(lines[first]).empty())
    {
        ++first;
    }
    while (last > first && TrimLeft(lines[last - 1]).empty())
    {
        --last;
    }
    std::string out;
    for (size_t i = first; i < last; ++i)
    {
        if (i > first)
        {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}

auto IsTagNameChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

auto IsLintDirectiveLine(const std::string& text, const Trivia& t) -> bool
{
    if (t.m_Kind != Trivia::Kind::LineComment || t.m_Span.m_Start >= t.m_Span.m_End || t.m_Span.m_End > text.size())
    {
        return false;
    }
    const auto k_Line = std::string_view(text).substr(t.m_Span.m_Start, t.m_Span.m_End - t.m_Span.m_Start);
    return k_Line.starts_with("//") && !k_Line.starts_with("///") && TrimLeft(k_Line.substr(2)).starts_with("agni:");
}

} // namespace

auto DocBlocks(const std::string& text, const std::vector<Trivia>& trivia) -> std::vector<DocBlock>
{
    std::vector<DocBlock> blocks;
    for (size_t i = 0; i < trivia.size();)
    {
        if (!IsDocLine(text, trivia[i]))
        {
            ++i;
            continue;
        }
        DocBlock block{trivia[i].m_Span, std::string::npos};
        size_t next = i + 1;
        if (!StartsLine(text, trivia[i].m_Span.m_Start))
        {
            blocks.push_back(block); // trailing `///`: documents nothing (W0701)
            i = next;
            continue;
        }
        // Extend over `///` lines one newline apart.
        while (next + 1 < trivia.size() && trivia[next].m_Kind == Trivia::Kind::Whitespace &&
               Newlines(text, trivia[next].m_Span) == 1 &&
               trivia[next + 1].m_Span.m_Start == trivia[next].m_Span.m_End && IsDocLine(text, trivia[next + 1]))
        {
            block.m_Span.m_End = trivia[next + 1].m_Span.m_End;
            next += 2;
        }
        // Allow `// agni:...` lint directive lines between a `///` doc block and
        // the documented declaration (one newline apart, no blank lines).
        size_t after = next;
        size_t prevEnd = block.m_Span.m_End;
        while (after + 1 < trivia.size() && trivia[after].m_Kind == Trivia::Kind::Whitespace &&
               trivia[after].m_Span.m_Start == prevEnd && Newlines(text, trivia[after].m_Span) == 1 &&
               trivia[after + 1].m_Span.m_Start == trivia[after].m_Span.m_End &&
               IsLintDirectiveLine(text, trivia[after + 1]))
        {
            prevEnd = trivia[after + 1].m_Span.m_End;
            after += 2;
        }
        // Directly above a token: at most one newline of whitespace, then no
        // further trivia.
        if (after < trivia.size() && trivia[after].m_Kind == Trivia::Kind::Whitespace &&
            trivia[after].m_Span.m_Start == prevEnd && Newlines(text, trivia[after].m_Span) <= 1)
        {
            const auto k_End = trivia[after].m_Span.m_End;
            const bool k_TriviaFollows = after + 1 < trivia.size() && trivia[after + 1].m_Span.m_Start == k_End;
            if (!k_TriviaFollows && k_End < text.size())
            {
                block.m_Target = k_End;
            }
        }
        blocks.push_back(block);
        i = after;
    }
    return blocks;
}

auto AttachDocComments(const Source& source, const std::vector<Token>& tokens, const std::vector<Trivia>& trivia,
                       Module& module) -> std::vector<Diagnostic>
{
    // First-token offset -> the doc span of the item starting there.
    std::map<size_t, Span*> items;
    const auto k_RegisterField = [&](Field& field)
    {
        // The parser stores a field span from its name. Annotations precede
        // visibility, and the two kinds of annotations are stored separately in
        // source order.
        const auto k_Name = field.m_Span;
        auto first = k_Name.m_Start;
        if (!field.m_Annotations.empty())
        {
            first = std::min(first, field.m_Annotations.front().m_Span.m_Start);
        }
        if (!field.m_UserAnnotations.empty())
        {
            first = std::min(first, field.m_UserAnnotations.front().m_Span.m_Start);
        }
        // A comment immediately before visibility was also valid before annotations
        // became documentation targets. Keep both spellings tied to one doc slot.
        if (first != k_Name.m_Start)
        {
            items[first] = &field.m_Doc;
        }
        const auto k_It = std::lower_bound(tokens.begin(), tokens.end(), k_Name.m_Start,
                                           [](const Token& t, size_t at)
                                           {
                                               return t.m_Span.m_Start < at;
                                           });
        const auto k_Prefix = field.m_PackageOnly ? 4 : 1; // pub(pkg) or pub
        if (k_It != tokens.end() && k_It->m_Span.m_Start == k_Name.m_Start && k_It - tokens.begin() >= k_Prefix &&
            std::prev(k_It, k_Prefix)->m_Text == "pub")
        {
            items[std::prev(k_It, k_Prefix)->m_Span.m_Start] = &field.m_Doc;
        }
        else
        {
            items[k_Name.m_Start] = &field.m_Doc;
        }
    };
    if (!tokens.empty() && (tokens.front().m_Text == "module" || !module.m_TargetConditions.empty()))
    {
        items[tokens.front().m_Span.m_Start] = &module.m_Doc;
    }
    for (auto& function : module.m_Functions)
    {
        items[function.m_Span.m_Start] = &function.m_Doc;
    }
    for (auto& constant : module.m_Constants)
    {
        items[constant.m_Span.m_Start] = &constant.m_Doc;
    }
    for (auto& alias : module.m_Aliases)
    {
        items[alias.m_Span.m_Start] = &alias.m_Doc;
    }
    for (auto& global : module.m_Globals)
    {
        items[global.m_Span.m_Start] = &global.m_Doc;
    }
    for (auto& structure : module.m_Structures)
    {
        items[structure.m_Span.m_Start] = &structure.m_Doc;
        for (auto& field : structure.m_Fields)
        {
            k_RegisterField(field);
        }
    }
    for (auto& enumeration : module.m_Enumerations)
    {
        items[enumeration.m_Span.m_Start] = &enumeration.m_Doc;
        for (auto& variant : enumeration.m_Variants)
        {
            items[variant.m_Span.m_Start] = &variant.m_Doc;
            for (auto& field : variant.m_Fields)
            {
                k_RegisterField(field);
            }
        }
    }
    // An interface, its requirements and its associated types (W0701 false
    // positive fix).
    for (auto& interface : module.m_Interfaces)
    {
        items[interface.m_Span.m_Start] = &interface.m_Doc;
        for (auto& requirement : interface.m_Requirements)
        {
            items[requirement.m_Span.m_Start] = &requirement.m_Doc;
        }
        for (auto& type : interface.m_Types)
        {
            // An associated type starts at `[ref] type` (AssociatedType::head); its
            // span is the name onward.
            items[type.m_Head == std::string::npos ? type.m_Span.m_Start : type.m_Head] = &type.m_Doc;
        }
    }
    // H4.1b: a conformance statement (`ArrayList<T: Share> impl unsafe Share;`
    // states its invariant in the `///` above it, spec 12 rule 7).
    for (auto& conformance : module.m_Conformances)
    {
        if (conformance.m_Statement)
        {
            items[conformance.m_TargetSpan.m_Start] = &conformance.m_Doc;
        }
    }
    std::vector<Diagnostic> warnings;
    for (const auto& block : DocBlocks(source.m_Text, trivia))
    {
        const auto k_Item = block.m_Target == std::string::npos ? items.end() : items.find(block.m_Target);
        if (k_Item == items.end() || k_Item->second->m_End != 0)
        {
            // A SAFETY tag directly above an unsafe block documents the block itself.
            // It has no item doc slot. W0932 still validates the tag and its class.
            const auto k_Comment = std::string_view(source.m_Text)
                                       .substr(block.m_Span.m_Start + 3, block.m_Span.m_End - block.m_Span.m_Start - 3);
            if (block.m_Target != std::string::npos && TrimLeft(k_Comment).starts_with("SAFETY("))
            {
                const auto k_It = std::lower_bound(tokens.begin(), tokens.end(), block.m_Target,
                                                   [](const Token& t, size_t at)
                                                   {
                                                       return t.m_Span.m_Start < at;
                                                   });
                if (k_It != tokens.end() && k_It->m_Span.m_Start == block.m_Target && k_It->m_Text == "unsafe" &&
                    std::next(k_It) != tokens.end() && std::next(k_It)->m_Text == "{")
                {
                    continue;
                }
            }
            const char* message =
                k_Item == items.end() ? "doc comment is not directly above an item" : "item already has a doc comment";
            Diagnostic warning{"W0701", message, block.m_Span, {}};
            warning.m_Location = source.Locate(block.m_Span);
            warnings.push_back(std::move(warning));
            continue;
        }
        *k_Item->second = block.m_Span;
    }
    return warnings;
}

auto ParseDocComment(std::string_view text, Span span) -> DocComment
{
    DocComment out;
    std::vector<std::string_view> body;
    std::vector<std::string_view> tagLines;
    bool inFence = false;
    const auto k_FinishTag = [&]
    {
        if (!out.m_Tags.empty())
        {
            out.m_Tags.back().m_Text = Join(tagLines);
        }
        tagLines.clear();
    };
    size_t pos = span.m_Start;
    while (pos < span.m_End)
    {
        const auto k_End = std::min(text.find('\n', pos), static_cast<size_t>(span.m_End));
        const auto k_Full = text.substr(pos, k_End - pos);
        const auto k_Raw = TrimLeft(k_Full);
        const size_t k_LineStart = pos + (k_Full.size() - k_Raw.size());
        pos = k_End + 1;
        if (!k_Raw.starts_with("///"))
        {
            continue; // the whitespace between block lines
        }
        auto line = TrimRight(k_Raw.substr(3));
        size_t offset = k_LineStart + 3;
        if (line.starts_with(' '))
        {
            line.remove_prefix(1);
            ++offset;
        }
        const auto k_Stripped = TrimLeft(line);
        if (k_Stripped.starts_with("```"))
        {
            inFence = !inFence;
        }
        const bool k_Tag = !inFence && k_Stripped.size() > 1 && k_Stripped[0] == '@' && IsTagNameChar(k_Stripped[1]);
        if (!k_Tag)
        {
            (out.m_Tags.empty() ? body : tagLines).push_back(line);
            continue;
        }
        k_FinishTag();
        size_t nameEnd = 1;
        while (nameEnd < k_Stripped.size() && IsTagNameChar(k_Stripped[nameEnd]))
        {
            ++nameEnd;
        }
        DocTag next;
        next.m_Name = std::string(k_Stripped.substr(1, nameEnd - 1));
        const size_t k_At = offset + static_cast<size_t>(line.size() - k_Stripped.size());
        next.m_Span = {k_At, k_At + k_Stripped.size()};
        auto rest = TrimLeft(k_Stripped.substr(nameEnd));
        if (next.m_Name == "param" || next.m_Name == "fails" || next.m_Name == "see")
        {
            const auto k_WordEnd = std::min(rest.find_first_of(" \t"), rest.size());
            next.m_Argument = std::string(rest.substr(0, k_WordEnd));
            rest = TrimLeft(rest.substr(k_WordEnd));
        }
        else if (next.m_Name == "example")
        {
            next.m_Argument = std::string(rest);
            rest = {};
        }
        out.m_Tags.push_back(std::move(next));
        tagLines.push_back(rest);
    }
    k_FinishTag();
    out.m_Body = Join(body);
    out.m_Summary = SummaryOf(out.m_Body);
    return out;
}

auto FenceInfo(std::string_view line) -> std::string_view
{
    line = TrimLeft(line);
    if (!line.starts_with("```"))
    {
        return {};
    }
    const size_t k_InfoAt = line.find_first_not_of('`');
    return k_InfoAt == std::string_view::npos ? std::string_view() : TrimLeft(TrimRight(line.substr(k_InfoAt)));
}

auto AgniInfo(std::string_view info) -> bool
{
    return info == "agni" || info.starts_with("agni ");
}

auto DocExamples(std::string_view text, Span span) -> std::vector<DocExample>
{
    // stage: 0 = after `@example`, waiting for ```agni; 1 = in it; 2 = waiting
    // for ```output; 3 = in it; -1 = outside an example.
    std::vector<DocExample> out;
    std::vector<DocExample> pending;
    int stage = -1;
    bool inFence = false;
    const auto k_Flush = [&]
    {
        if (stage >= 1)
        {
            out.push_back(std::move(pending.back()));
        }
        pending.clear();
        stage = -1;
    };
    size_t pos = span.m_Start;
    while (pos < span.m_End)
    {
        const auto k_End = std::min(text.find('\n', pos), static_cast<size_t>(span.m_End));
        const auto k_Full = text.substr(pos, k_End - pos);
        const auto k_Raw = TrimLeft(k_Full);
        const size_t k_LineStart = pos + (k_Full.size() - k_Raw.size());
        pos = k_End + 1;
        if (!k_Raw.starts_with("///"))
        {
            continue;
        }
        auto line = TrimRight(k_Raw.substr(3));
        if (line.starts_with(' '))
        {
            line.remove_prefix(1);
        }
        const auto k_Stripped = TrimLeft(line);
        if (k_Stripped.starts_with("```"))
        {
            inFence = !inFence;
            const auto k_Info = FenceInfo(k_Stripped);
            if (stage == 0 && inFence && AgniInfo(k_Info))
            {
                const auto k_Extra = TrimLeft(k_Info.substr(4));
                auto& attrs = pending.back().m_Attrs;
                attrs += attrs.empty() || k_Extra.empty() ? "" : " ";
                attrs += k_Extra;
                pending.back().m_Fence = k_LineStart;
                stage = 1;
            }
            else if (stage == 1 && !inFence)
            {
                stage = 2;
            }
            else if (stage == 2 && inFence && k_Info == "output")
            {
                pending.back().m_Output = "";
                stage = 3;
            }
            else if (stage == 3 && !inFence)
            {
                k_Flush();
            }
            continue;
        }
        if (!inFence && k_Stripped.size() > 1 && k_Stripped[0] == '@' && IsTagNameChar(k_Stripped[1]))
        {
            k_Flush();
            size_t nameEnd = 1;
            while (nameEnd < k_Stripped.size() && IsTagNameChar(k_Stripped[nameEnd]))
            {
                ++nameEnd;
            }
            if (k_Stripped.substr(1, nameEnd - 1) == "example")
            {
                pending.push_back({std::string(TrimLeft(k_Stripped.substr(nameEnd))), "", {}, 0});
                stage = 0;
            }
            continue;
        }
        if (stage == 1)
        {
            pending.back().m_Code += std::string(line) + "\n";
        }
        else if (stage == 3)
        {
            if (auto& output = pending.back().m_Output)
            {
                *output += std::string(line) + "\n";
            }
        }
    }
    k_Flush();
    return out;
}

auto SummaryOf(std::string_view body) -> std::string
{
    std::string out;
    for (size_t i = 0; i < body.size(); ++i)
    {
        const char k_C = body[i];
        if (k_C == '\n')
        {
            if (i + 1 < body.size() && body[i + 1] == '\n')
            {
                break; // paragraph end
            }
            out += ' ';
            continue;
        }
        out += k_C;
        if (k_C == '.' && (i + 1 == body.size() || body[i + 1] == ' ' || body[i + 1] == '\n'))
        {
            break;
        }
    }
    return out;
}

} // namespace Agni::Doc
