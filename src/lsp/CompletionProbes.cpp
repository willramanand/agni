#include "lsp/CompletionInternal.hpp"

#include "analysis/ResolutionIndex.hpp"
#include "lsp/TextScan.hpp"
#include "sema/NameLookup.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni::Lsp
{

auto IdentifierChar(char c) -> bool
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

auto SkipBlankBack(const std::string& text, size_t at) -> size_t
{
    while (at > 0 && std::isspace(static_cast<unsigned char>(text[at - 1])))
    {
        --at;
    }
    return at;
}

auto WordBack(const std::string& text, size_t at) -> size_t
{
    while (at > 0 && IdentifierChar(text[at - 1]))
    {
        --at;
    }
    return at;
}

// The word that ends at `end` after skipping blanks back, and where it starts.
auto WordBefore(const std::string& text, size_t end) -> std::pair<std::string_view, size_t>
{
    end = SkipBlankBack(text, end);
    const auto k_Start = WordBack(text, end);
    return {std::string_view(text).substr(k_Start, end - k_Start), k_Start};
}

// A hover detail without its `module m` first line.
auto ShortDetail(std::string detail) -> std::string
{
    if (detail.starts_with("module "))
    {
        const auto k_Line = detail.find('\n');
        if (k_Line != std::string::npos)
        {
            detail.erase(0, k_Line + 1);
        }
    }
    return detail;
}

auto StartsWithFolded(const std::string& label, const std::string& prefix) -> bool
{
    if (prefix.size() > label.size())
    {
        return false;
    }
    for (size_t i = 0; i < prefix.size(); ++i)
    {
        if (std::tolower(static_cast<unsigned char>(label[i])) != std::tolower(static_cast<unsigned char>(prefix[i])))
        {
            return false;
        }
    }
    return true;
}

auto Scan(const std::string& text, size_t end) -> Lexical
{
    Lexical result;
    size_t i = 0;
    while (i < end)
    {
        if (text.compare(i, 2, "//") == 0)
        {
            const auto k_Line = text.find('\n', i);
            if (k_Line == std::string::npos || k_Line >= end)
            {
                result.m_Hidden = true;
                return result;
            }
            i = k_Line;
            continue;
        }
        if (text.compare(i, 2, "/*") == 0)
        {
            const auto k_Close = text.find("*/", i + 2);
            if (k_Close == std::string::npos || k_Close + 2 > end)
            {
                result.m_Hidden = true;
                return result;
            }
            i = k_Close + 2;
            continue;
        }
        const char k_C = text[i];
        if (k_C == '"')
        {
            ++i;
            while (i < end && text[i] != '"' && text[i] != '\n')
            {
                i += text[i] == '\\' ? 2 : 1;
            }
            if (i >= end)
            {
                result.m_Hidden = true;
                return result;
            }
            ++i;
            continue;
        }
        if (k_C == '(' || k_C == '[' || k_C == '{')
        {
            result.m_Open.push_back(k_C);
        }
        else if ((k_C == ')' || k_C == ']' || k_C == '}') && !result.m_Open.empty())
        {
            result.m_Open.pop_back();
        }
        ++i;
    }
    return result;
}

// The word at `start` is (part of) the module declaration's name: `module
// a::b|;`, the file's first token (the parser needs it first; only blanks and
// comments come before it). A probe there renames the root module: the checker
// records nothing for it and the recheck refuses its base
// ("module name"), so it costs full analyses for keywords only (D339). A later
// `module` line (a body, a comment's text) is not the declaration (D340).
auto ModuleNameSlot(const std::string& text, size_t start) -> bool
{
    size_t at = 0;
    while (at < start)
    {
        if (text[at] == ' ' || text[at] == '\t' || text[at] == '\r' || text[at] == '\n')
        {
            ++at;
        }
        else if (text.compare(at, 2, "//") == 0)
        {
            at = text.find('\n', at);
        }
        else if (text.compare(at, 2, "/*") == 0)
        {
            at = text.find("*/", at + 2);
            at = at == std::string::npos ? at : at + 2;
        }
        else
        {
            break;
        }
        if (at == std::string::npos)
        {
            return false;
        }
    }
    constexpr std::string_view k_Eyword = "module";
    if (at >= start || text.compare(at, k_Eyword.size(), k_Eyword) != 0)
    {
        return false;
    }
    at += k_Eyword.size();
    if (at >= start || (text[at] != ' ' && text[at] != '\t'))
    {
        return false;
    }
    for (; at < start; ++at)
    {
        const char k_C = text[at];
        if (k_C != ' ' && k_C != '\t' && k_C != ':' && k_C != '_' && !std::isalnum(static_cast<unsigned char>(k_C)))
        {
            return false;
        }
    }
    return true;
}

namespace
{

// The statement being typed at the end of `head` is a `for (` head: the text
// after the last `{`, `}` or `;` starts with the `for` keyword.
auto InForHead(const std::string& head) -> bool
{
    const auto k_Cut = head.find_last_of("{};");
    size_t at = k_Cut == std::string::npos ? 0 : k_Cut + 1;
    while (at < head.size() && std::isspace(static_cast<unsigned char>(head[at])))
    {
        ++at;
    }
    return head.compare(at, 3, "for") == 0 && at + 3 < head.size() && !IdentifierChar(head[at + 3]);
}

// The `{` frame opens a field list: `struct S {`, or a variant's `{` inside
// `enum E {`.
auto DeclaresFields(const std::string& text, const TextScan& scan, int32_t frame) -> bool
{
    const auto& fields = scan.m_Frames[static_cast<size_t>(frame)];
    const auto [k_Name, k_NameStart] = WordBefore(text, fields.m_Start);
    if (!k_Name.empty() && WordBefore(text, k_NameStart).first == "struct")
    {
        return true;
    }
    if (k_Name.empty() || fields.m_Parent < 0)
    {
        return false;
    }
    const auto& body = scan.m_Frames[static_cast<size_t>(fields.m_Parent)];
    if (body.m_Open != '{')
    {
        return false;
    }
    const auto [k_Enumeration, k_EnumerationStart] = WordBefore(text, body.m_Start);
    return !k_Enumeration.empty() && WordBefore(text, k_EnumerationStart).first == "enum";
}

// A `:` at `colon` ends a binding, parameter, field or return-type introducer.
auto ColonStartsType(const std::string& text, size_t colon) -> bool
{
    const auto k_Before = SkipBlankBack(text, colon);
    if (k_Before > 0 && text[k_Before - 1] == ')')
    {
        return true; // `fn f(): T`
    }
    const auto [k_Name, k_NameStart] = WordBefore(text, colon);
    if (k_Name.empty())
    {
        return false;
    }
    const auto [k_Keyword, k_KeywordStart] = WordBefore(text, k_NameStart);
    if (!k_Keyword.empty())
    {
        return k_Keyword == "let" || k_Keyword == "var" || k_Keyword == "const" || k_Keyword == "pub";
    }
    const auto k_Previous = SkipBlankBack(text, k_NameStart);
    if (k_Previous == 0)
    {
        return false;
    }
    const char k_Separator = text[k_Previous - 1];
    const auto k_Scan = ScanText(text, {colon});
    const auto k_Frame = k_Scan.m_Innermost[0];
    if (k_Frame < 0)
    {
        return false;
    }
    const auto k_Open = k_Scan.m_Frames[static_cast<size_t>(k_Frame)].m_Open;
    if (k_Open == '(')
    {
        return k_Separator == '(' || k_Separator == ','; // a parameter; calls never name arguments
    }
    return k_Open == '{' && (k_Separator == '{' || k_Separator == ';' || k_Separator == ',') &&
           DeclaresFields(text, k_Scan, k_Frame);
}

// The `;` right after the type word at `start` when that word ends a `let` /
// `var` binding's annotation with no initializer (`let p: Po;`), else npos.
// Textual: the statement is read back to the previous `;` `{` `}`.
auto UninitializedBindingEnd(const std::string& text, size_t start) -> size_t
{
    constexpr auto k_None = std::string::npos;
    size_t after = start;
    while (after < text.size() && IdentifierChar(text[after]))
    {
        ++after;
    }
    while (after < text.size() && std::isspace(static_cast<unsigned char>(text[after])))
    {
        ++after;
    }
    if (after >= text.size() || text[after] != ';')
    {
        return k_None;
    }
    const auto k_Statement = text.find_last_of(";{}", start == 0 ? 0 : start - 1);
    size_t first = k_Statement == k_None ? 0 : k_Statement + 1;
    while (first < start && std::isspace(static_cast<unsigned char>(text[first])))
    {
        ++first;
    }
    size_t wordEnd = first;
    while (wordEnd < start && IdentifierChar(text[wordEnd]))
    {
        ++wordEnd;
    }
    const std::string_view k_Keyword(text.data() + first, wordEnd - first);
    return k_Keyword == "let" || k_Keyword == "var" ? after : k_None;
}

} // namespace

// Probe texts tried in order until the checker records the probe (D232): in
// place; as an initializer field name (`name: 0`); with the open calls /
// indexes closed and the statement ended, for a statement still being typed.
auto ProbeTexts(const std::string& text, size_t start, size_t end, const Lexical& lexical) -> std::vector<std::string>
{
    const auto k_Head = text.substr(0, start) + std::string(k_ProbeIdentifier);
    const auto k_Tail = text.substr(end);
    std::vector<std::string> texts{k_Head + k_Tail};
    size_t before = start;
    while (before > 0 && std::isspace(static_cast<unsigned char>(text[before - 1])))
    {
        --before;
    }
    const char k_Previous = before ? text[before - 1] : '\0';
    if (!lexical.m_Open.empty() && lexical.m_Open.back() == '{' && (k_Previous == '{' || k_Previous == ','))
    {
        texts.push_back(k_Head + ": 0" + k_Tail);
    }
    std::string closers;
    for (auto at = lexical.m_Open.rbegin(); at != lexical.m_Open.rend() && *at != '{'; ++at)
    {
        closers += *at == '(' ? ')' : ']';
    }
    if (std::find(lexical.m_Open.begin(), lexical.m_Open.end(), '{') != lexical.m_Open.end())
    {
        texts.push_back(k_Head + closers + ";" + k_Tail);
        if (!closers.empty() && closers.find(')') != std::string::npos && InForHead(k_Head))
        {
            texts.push_back(k_Head + closers + " {}" + k_Tail);
            size_t tailAfter = 0;
            while (tailAfter < k_Tail.size() && std::isspace(static_cast<unsigned char>(k_Tail[tailAfter])))
            {
                ++tailAfter;
            }
            if (tailAfter < k_Tail.size() && k_Tail[tailAfter] == ')')
            {
                texts.push_back(k_Head + closers + " {}" + k_Tail.substr(tailAfter + 1));
            }
        }
    }
    std::vector<std::string> unique;
    for (auto& candidate : texts)
    {
        if (std::find(unique.begin(), unique.end(), candidate) == unique.end())
        {
            unique.push_back(std::move(candidate));
        }
    }
    return unique;
}

// The module qualifier typed before the cursor's name (`geo::`, empty when
// none) when `start` is in a type slot, else nullopt. Walks back over the
// enclosing type (`Result<i32, |`, `&mut |`, `(|)?`) to what introduced it: `:`,
// `as`, `fails` or `type T =`.
auto TypeSlot(const std::string& text, size_t start) -> std::optional<std::string>
{
    size_t at = start;
    for (;;)
    {
        const auto k_Colons = SkipBlankBack(text, at);
        if (k_Colons < 2 || text[k_Colons - 1] != ':' || text[k_Colons - 2] != ':')
        {
            break;
        }
        const auto [k_Segment, k_SegmentStart] = WordBefore(text, k_Colons - 2);
        if (k_Segment.empty())
        {
            return std::nullopt;
        }
        at = k_SegmentStart;
    }
    auto qualifier = text.substr(at, start - at);
    size_t angles = 0;
    size_t parens = 0;
    size_t brackets = 0;
    size_t commas = 0;
    bool first = true;
    const auto k_Introduced = [&]
    {
        return angles == 0 && parens == 0 && brackets == 0 && commas == 0 ? std::optional<std::string>(qualifier)
                                                                          : std::nullopt;
    };
    for (;; first = false)
    {
        at = SkipBlankBack(text, at);
        if (at == 0)
        {
            return std::nullopt;
        }
        const char k_C = text[at - 1];
        if (IdentifierChar(k_C))
        {
            const auto k_WordStart = WordBack(text, at);
            const std::string_view k_Word(text.data() + k_WordStart, at - k_WordStart);
            if (k_Word == "as" || k_Word == "fails")
            {
                return k_Introduced();
            }
            if (first && k_Word != "mut" && k_Word != "own")
            {
                return std::nullopt; // `i32 |`: a name right before the cursor ends no
                                     // type
            }
            at = k_WordStart;
        }
        else if (k_C == ':')
        {
            if (at >= 2 && text[at - 2] == ':')
            {
                at -= 2; // a path inside the enclosing type
            }
            else
            {
                return ColonStartsType(text, at - 1) ? k_Introduced() : std::nullopt;
            }
        }
        else if (k_C == '=')
        {
            if (at >= 2 && std::string_view("=!<>").find(text[at - 2]) != std::string_view::npos)
            {
                return std::nullopt;
            }
            const auto [k_Name, k_NameStart] = WordBefore(text, at - 1);
            return !k_Name.empty() && WordBefore(text, k_NameStart).first == "type" ? k_Introduced() : std::nullopt;
        }
        else if (std::string_view("&?<>,()[]").find(k_C) != std::string_view::npos)
        {
            switch (k_C)
            {
            case '>':
                ++angles;
                break;
            case '<':
                if (angles > 0)
                {
                    --angles;
                    break;
                }
                if (const auto k_Generic = WordBefore(text, at - 1).first;
                    k_Generic != "Result" && k_Generic != "Slice" && k_Generic != "SliceMut")
                {
                    return std::nullopt;
                }
                commas = 0; // the commas walked so far separate this `<`'s arguments
                break;
            case ',':
                commas += angles == 0 && parens == 0 && brackets == 0 ? 1 : 0;
                break;
            case ')':
                ++parens;
                break;
            case '(':
                if (parens == 0)
                {
                    commas = 0; // tuple type slots `(A, |)` reset commas to the
                                // enclosing `(`
                }
                else
                {
                    --parens; // unmatched: `(T)?` continues outward
                }
                break;
            case ']':
                ++brackets;
                break;
            case '[':
                if (brackets == 0)
                {
                    return std::nullopt; // an array length is a value
                }
                --brackets;
                break;
            default: // `&`, `?`
                break;
            }
            --at;
        }
        else
        {
            return std::nullopt;
        }
    }
}

// `text` with `type __crux_probe_slot = <qualifier>__crux_probe;` after the
// imports (or the module declaration) and the probe identifier's offset in it,
// or nullopt when the cursor is not past that point.
auto SlotProbeText(const std::string& text, size_t start, const std::string& qualifier)
    -> std::optional<std::pair<std::string, size_t>>
{
    const auto k_Scan = ScanText(text);
    size_t insert = 0;
    if (!k_Scan.m_Imports.empty())
    {
        insert = k_Scan.m_Imports.back().m_End;
    }
    else
    {
        for (const auto& cut : k_Scan.Cuts(-1))
        {
            if (!cut.m_Comma && cut.m_End < text.size() && text[cut.m_End] == ';')
            {
                insert = cut.m_Next;
                break;
            }
        }
    }
    // 0: no import and no `module` line; the header is mandatory (parser), so the
    // text cannot load and there is no insertion point.
    if (insert == 0 || insert > start)
    {
        return std::nullopt;
    }
    const auto k_Head = text.substr(0, insert) + "\ntype " + std::string(k_SlotAlias) + " = " + qualifier;
    const size_t k_Focus = k_Head.size();
    auto tail = text.substr(insert);
    // c-debt-batch11: `let p: Po;` (no initializer) is E0901 in the parser, which
    // no statement recovery skips, so the whole probe text failed to load; the
    // probe gives the binding a placeholder initializer (only the alias above is
    // read).
    if (const auto k_Semicolon = UninitializedBindingEnd(text, start); k_Semicolon != std::string::npos)
    {
        tail.insert(k_Semicolon - insert, " = 0");
    }
    return std::pair{k_Head + std::string(k_ProbeIdentifier) + ";\n" + tail, k_Focus};
}

} // namespace Agni::Lsp
