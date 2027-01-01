#include "lint/SafetyComments.hpp"

#include <utility>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "lint/SourceIndex.hpp"
#include "source/SourceFile.hpp"

namespace Agni
{

auto IsValidSafetyClass(std::string_view tag) -> bool
{
    if (tag.size() == 2 && tag[0] == 'M' && tag[1] >= '1' && tag[1] <= '7')
    {
        return true;
    }
    static constexpr std::string_view k_Classes[] = {
        "owner", "immutable", "sync", "handle", "confined", "carried", "ffi", "init", "pun", "raw-rw", "parts", "alloc",
    };
    for (const auto k_Valid : k_Classes)
    {
        if (tag == k_Valid)
        {
            return true;
        }
    }
    return false;
}

void CollectPrecedingComments(const Source& source, const SourceIndex& index, Span target, Span trailingWindow,
                              std::vector<Span>& out)
{
    const std::string_view k_Text = source.m_Text;
    const size_t k_Ls = LineStartOf(k_Text, target.m_Start);
    CollectCommentsOverlapping(index, {k_Ls, target.m_Start}, out);
    if (trailingWindow.m_Start < trailingWindow.m_End && trailingWindow.m_End <= k_Text.size())
    {
        CollectCommentsOverlapping(index, trailingWindow, out);
    }
    size_t cursor = k_Ls;
    while (cursor > 0)
    {
        const size_t k_PrevEnd = cursor - 1;
        const size_t k_PrevStart = LineStartOf(k_Text, k_PrevEnd);
        const std::string_view k_Line = k_Text.substr(k_PrevStart, k_PrevEnd - k_PrevStart);
        if (LineIsBlank(k_Line))
        {
            break;
        }
        size_t nonWs = 0;
        while (nonWs < k_Line.size() && (k_Line[nonWs] == ' ' || k_Line[nonWs] == '\t'))
        {
            ++nonWs;
        }
        if (nonWs < k_Line.size() && k_Line[nonWs] == '@')
        {
            cursor = k_PrevStart;
            continue;
        }
        std::vector<Span> onLine;
        CollectCommentsOverlapping(index, {k_PrevStart, k_PrevEnd}, onLine);
        if (onLine.empty())
        {
            break;
        }
        const size_t k_FirstC = onLine.front().m_Start;
        if (k_FirstC > k_PrevStart && !LineIsBlank(k_Text.substr(k_PrevStart, k_FirstC - k_PrevStart)))
        {
            break;
        }
        out.insert(out.end(), onLine.begin(), onLine.end());
        cursor = k_PrevStart;
    }
}

auto InspectSafetyComment(std::string_view text, Span cspan) -> SafetyVerdict
{
    SafetyVerdict verdict;
    if (cspan.m_Start >= cspan.m_End || cspan.m_End > text.size())
    {
        return verdict;
    }
    const std::string_view k_Raw = text.substr(cspan.m_Start, cspan.m_End - cspan.m_Start);
    std::string_view trimmedRaw = k_Raw;
    while (!trimmedRaw.empty() && (trimmedRaw.front() == ' ' || trimmedRaw.front() == '\t'))
    {
        trimmedRaw.remove_prefix(1);
    }
    const bool k_IsBlockComment = trimmedRaw.starts_with("/*");
    size_t pos = 0;
    while (pos < k_Raw.size())
    {
        const size_t k_Nl = k_Raw.find('\n', pos);
        const size_t k_LineEnd = k_Nl == std::string_view::npos ? k_Raw.size() : k_Nl;
        std::string_view line = k_Raw.substr(pos, k_LineEnd - pos);
        while (!line.empty() && (line.front() == ' ' || line.front() == '\t'))
        {
            line.remove_prefix(1);
        }
        const bool k_IsDoc = !k_IsBlockComment && line.starts_with("///") && !line.starts_with("////");
        const size_t k_SafetyPos = line.find("SAFETY");
        if (k_SafetyPos != std::string_view::npos)
        {
            const bool k_BoundaryOk = k_SafetyPos == 0 || !WordByte(line[k_SafetyPos - 1]);
            const size_t k_AfterKw = k_SafetyPos + 6;
            const bool k_AfterOk = k_AfterKw == line.size() || !WordByte(line[k_AfterKw]);
            if (k_BoundaryOk && k_AfterOk)
            {
                if (!k_IsDoc)
                {
                    if (verdict.m_Kind == SafetyParse::Missing)
                    {
                        verdict = {SafetyParse::NonDocComment, {}, cspan};
                    }
                }
                else
                {
                    const std::string_view k_Tail = line.substr(k_AfterKw);
                    if (k_Tail.starts_with('('))
                    {
                        const size_t k_Close = k_Tail.find(')');
                        if (k_Close == std::string_view::npos)
                        {
                            return {SafetyParse::InvalidClass, std::string(k_Tail), cspan};
                        }
                        std::string_view tag = k_Tail.substr(1, k_Close - 1);
                        while (!tag.empty() && (tag.front() == ' ' || tag.front() == '\t'))
                        {
                            tag.remove_prefix(1);
                        }
                        while (!tag.empty() && (tag.back() == ' ' || tag.back() == '\t'))
                        {
                            tag.remove_suffix(1);
                        }
                        if (IsValidSafetyClass(tag))
                        {
                            return {SafetyParse::Valid, {}, cspan};
                        }
                        return {SafetyParse::InvalidClass, std::string(tag), cspan};
                    }
                    if (verdict.m_Kind == SafetyParse::Missing)
                    {
                        verdict = {SafetyParse::InvalidClass, "", cspan};
                    }
                }
            }
        }
        if (k_Nl == std::string_view::npos)
        {
            break;
        }
        pos = k_Nl + 1;
    }
    return verdict;
}

void CheckSafetyTarget(const Source& source, const SourceIndex& index, Span target, Span trailingWindow, Span extraDoc,
                       std::string op, std::string missingMsg, std::vector<Diagnostic>& out)
{
    std::vector<Span> comments;
    if (extraDoc.m_Start < extraDoc.m_End && extraDoc.m_End <= source.m_Text.size())
    {
        comments.push_back(extraDoc);
    }
    CollectPrecedingComments(source, index, target, trailingWindow, comments);

    SafetyVerdict best;
    for (const Span k_C : comments)
    {
        const SafetyVerdict k_V = InspectSafetyComment(source.m_Text, k_C);
        if (k_V.m_Kind == SafetyParse::Valid)
        {
            return;
        }
        if ((k_V.m_Kind == SafetyParse::InvalidClass && best.m_Kind != SafetyParse::InvalidClass) ||
            (k_V.m_Kind == SafetyParse::NonDocComment && best.m_Kind == SafetyParse::Missing))
        {
            best = k_V;
        }
    }

    if (best.m_Kind == SafetyParse::InvalidClass)
    {
        std::string msg = best.m_BadTag.empty() ? "invalid `/// SAFETY(...)` tag: specify a safety class in "
                                                  "parentheses (owner, immutable, sync, handle, confined, "
                                                  "carried, ffi, init, pun, raw-rw, parts, alloc)"
                                                : "invalid SAFETY class '" + best.m_BadTag +
                                                      "' (expected owner, immutable, sync, handle, confined, "
                                                      "carried, ffi, init, pun, raw-rw, parts, alloc)";
        auto d = DiagnosticRules::Error(source, DiagnosticRules::k_SafetyInvalidTag, best.m_Span, std::move(msg),
                                        std::move(op), "Tag unsafe code with `/// SAFETY(<class>): <justification>`.");
        out.push_back(std::move(d));
        return;
    }

    std::string note = best.m_Kind == SafetyParse::NonDocComment
                           ? "Use a `/// SAFETY(<class>): <justification>` doc comment rather "
                             "than `//`."
                           : "Document the safety invariant above the unsafe construct using "
                             "`/// SAFETY(<class>): <justification>`.";
    auto d = DiagnosticRules::Error(source, DiagnosticRules::k_SafetyMissingTag, target, std::move(missingMsg),
                                    std::move(op), std::move(note));
    out.push_back(std::move(d));
}

} // namespace Agni
