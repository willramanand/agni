#include "sema/passes/Deprecation.hpp"

#include <cctype>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Annotation.hpp"
#include "model/Declarations.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "sema/body/References.hpp"
#include "sema/passes/DeprecationScope.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Annotations.hpp"

namespace Agni
{

auto FindDeprecation(const std::vector<BuiltinAnnotation>& annotations) -> std::optional<Annotations::DeprecationInfo>
{
    for (const auto& a : annotations)
    {
        if (a.m_Space == "lint" && a.m_Name == "deprecated")
        {
            Annotations::DeprecationInfo info;
            if (!a.m_MoreTexts.empty())
            {
                info.m_Since = a.m_MoreTexts.front();
            }
            if (a.m_Text)
            {
                info.m_Note = *a.m_Text;
            }
            return info;
        }
    }
    return std::nullopt;
}

namespace
{
auto CommentAllowsW0937(std::string_view raw) -> bool
{
    std::string lower;
    lower.reserve(raw.size());
    for (const char k_RawCh : raw)
    {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(k_RawCh))));
    }
    const auto k_ContainsWord = [&](std::string_view needle)
    {
        const auto k_IsWord = [](char c)
        {
            const auto k_U = static_cast<unsigned char>(c);
            return std::isalnum(k_U) != 0 || c == '_';
        };
        size_t p = 0;
        while ((p = lower.find(needle, p)) != std::string_view::npos)
        {
            const bool k_LeftOk = p == 0 || !k_IsWord(lower[p - 1]);
            const bool k_RightOk = p + needle.size() >= lower.size() || !k_IsWord(lower[p + needle.size()]);
            if (k_LeftOk && k_RightOk)
            {
                return true;
            }
            ++p;
        }
        return false;
    };
    if (k_ContainsWord("nolint") || lower.find("lint:ignore") != std::string::npos)
    {
        return true;
    }
    for (const std::string_view k_Prefix : {"agni:allow", "crux:allow", "allow"})
    {
        size_t pos = 0;
        while ((pos = lower.find(k_Prefix, pos)) != std::string::npos)
        {
            const size_t k_After = pos + k_Prefix.size();
            if (k_Prefix != "allow" && (k_After >= lower.size() || lower[k_After] != '('))
            {
                return true;
            }
            if (k_After < lower.size() && lower[k_After] == '(')
            {
                const size_t k_Close = lower.find(')', k_After + 1);
                const std::string_view k_Inside =
                    k_Close == std::string::npos ? std::string_view(lower).substr(k_After + 1)
                                                 : std::string_view(lower).substr(k_After + 1, k_Close - (k_After + 1));
                if (k_Inside.find("w0937") != std::string::npos ||
                    k_Inside.find("deprecated.use") != std::string::npos || k_Inside.find("all") != std::string::npos)
                {
                    return true;
                }
            }
            pos = k_After;
        }
    }
    return false;
}

auto IsW0937Suppressed(const Source& source, Span span) -> bool
{
    const std::string_view k_Text = source.m_Text;
    if (span.m_Start >= span.m_End || span.m_End > k_Text.size())
    {
        return false;
    }
    const auto k_LineStartOf = [&](size_t at)
    {
        while (at > 0 && k_Text[at - 1] != '\n')
        {
            --at;
        }
        return at;
    };
    const auto k_LineEndOf = [&](size_t at)
    {
        while (at < k_Text.size() && k_Text[at] != '\n')
        {
            ++at;
        }
        return at;
    };
    const auto k_CheckRangeComments = [&](size_t from, size_t to, bool requirePureComment)
    {
        size_t i = from;
        while (i < to)
        {
            if (k_Text[i] == '"' || k_Text[i] == '\'')
            {
                if (requirePureComment)
                {
                    return false;
                }
                const char k_Q = k_Text[i++];
                while (i < to && k_Text[i] != k_Q)
                {
                    if (k_Text[i] == '\\' && i + 1 < to)
                    {
                        i += 2;
                    }
                    else
                    {
                        ++i;
                    }
                }
                if (i < to)
                {
                    ++i;
                }
                continue;
            }
            if (k_Text[i] == '/' && i + 1 < to && k_Text[i + 1] == '/')
            {
                const size_t k_Start = i;
                i += 2;
                while (i < to && k_Text[i] != '\n')
                {
                    ++i;
                }
                if (CommentAllowsW0937(k_Text.substr(k_Start, i - k_Start)))
                {
                    return true;
                }
                continue;
            }
            if (k_Text[i] == '/' && i + 1 < to && k_Text[i + 1] == '*')
            {
                const size_t k_Start = i;
                i += 2;
                while (i + 1 < to && (k_Text[i] != '*' || k_Text[i + 1] != '/'))
                {
                    ++i;
                }
                i = (i + 1 < to) ? i + 2 : to;
                if (CommentAllowsW0937(k_Text.substr(k_Start, i - k_Start)))
                {
                    return true;
                }
                continue;
            }
            if (requirePureComment && k_Text[i] != ' ' && k_Text[i] != '\t' && k_Text[i] != '\r')
            {
                return false;
            }
            ++i;
        }
        return false;
    };

    const size_t k_Ls = k_LineStartOf(span.m_Start);
    const size_t k_EndLe = k_LineEndOf(span.m_End);
    if (k_CheckRangeComments(k_Ls, k_EndLe, false))
    {
        return true;
    }

    size_t cursor = k_Ls;
    while (cursor > 0)
    {
        const size_t k_PrevEnd = cursor - 1;
        const size_t k_PrevStart = k_LineStartOf(k_PrevEnd);
        const std::string_view k_Line = k_Text.substr(k_PrevStart, k_PrevEnd - k_PrevStart);
        bool blank = true;
        size_t nonWs = 0;
        for (size_t k = 0; k < k_Line.size(); ++k)
        {
            if (k_Line[k] != ' ' && k_Line[k] != '\t' && k_Line[k] != '\r')
            {
                blank = false;
                nonWs = k;
                break;
            }
        }
        if (blank)
        {
            break;
        }
        if (k_Line[nonWs] == '@')
        {
            cursor = k_PrevStart;
            continue;
        }
        if (k_CheckRangeComments(k_PrevStart, k_PrevEnd, true))
        {
            return true;
        }
        if (nonWs + 1 >= k_Line.size() || k_Line[nonWs] != '/' ||
            (k_Line[nonWs + 1] != '/' && k_Line[nonWs + 1] != '*'))
        {
            break;
        }
        cursor = k_PrevStart;
    }
    return false;
}

} // namespace

void EmitDeprecationWarning(const Program& program, const Unit& unit, Source& src, Span span, std::string_view itemName,
                            const Annotations::DeprecationInfo& info, const void* declPtr)
{
    if (DeprecatedSuppressGuard::Suppressed() || program.m_Navigating || unit.m_ShippedStd || unit.m_SnapshotHydrated)
    {
        return;
    }
    if (declPtr && declPtr == DeprecatedOwnerGuard::Owner())
    {
        return;
    }
    if (span.m_Start >= span.m_End || span.m_End > src.m_Text.size())
    {
        return;
    }
    if (IsW0937Suppressed(src, span))
    {
        return;
    }
    std::string msg = Annotations::FormatDeprecationMessage(itemName, info);
    for (const auto& w : src.m_Warnings)
    {
        if (w.m_Code == DiagnosticRules::k_DeprecatedUse.m_Code && w.m_Span.m_Start == span.m_Start &&
            w.m_Span.m_End == span.m_End && w.m_Message == msg)
        {
            return;
        }
    }
    Diagnostic d;
    d.m_Code = DiagnosticRules::k_DeprecatedUse.m_Code;
    d.m_Message = std::move(msg);
    d.m_Span = span;
    d.m_Location = src.Locate(span);
    auto& facts = d.m_Facts.emplace();
    facts.m_Kind = DiagnosticRules::k_DeprecatedUse.m_Kind;
    facts.m_Rule = DiagnosticRules::k_DeprecatedUse.m_Name;
    facts.m_Operation = "use-deprecated";
    facts.m_Place = std::string(itemName);
    if (!info.m_Note.empty())
    {
        facts.m_Notes.push_back(info.m_Note);
    }
    src.m_Warnings.push_back(std::move(d));
}
void WarnVariantDeprecated(const Program& program, const Unit& unit, Source& s, const Enumeration& enumeration,
                           size_t variantIdx, Span span)
{
    const Enumeration& base = enumeration.m_InstanceOf ? *enumeration.m_InstanceOf : enumeration;
    if (variantIdx >= base.m_Variants.size())
    {
        return;
    }
    const auto* owner = FindUnitByModule(program, base.m_ModuleName);
    if (!owner || !owner->m_Source)
    {
        return;
    }
    const auto& v = base.m_Variants[variantIdx];
    Annotations::DeprecationInfo info;
    if (Annotations::ParseLeadingDeprecation(owner->m_Source->m_Text, v.m_Span.m_Start, v.m_Span.m_End, info))
    {
        EmitDeprecationWarning(program, unit, s, span, base.m_Name + "." + v.m_Name, info, &v);
    }
}
void WarnConstantDeprecated(const Program& program, const Unit& unit, Source& s, const Unit* owner, const Constant& c,
                            Span span)
{
    if (!owner || !owner->m_Source)
    {
        return;
    }
    Annotations::DeprecationInfo info;
    if (Annotations::ParseLeadingDeprecation(owner->m_Source->m_Text, c.m_Span.m_Start, c.m_Span.m_End, info))
    {
        EmitDeprecationWarning(program, unit, s, span, c.m_Name, info, &c);
    }
}
void WarnGlobalDeprecated(const Program& program, const Unit& unit, Source& s, const GlobalDeclaration& g, Span span)
{
    if (const auto k_Info = FindDeprecation(g.m_Annotations))
    {
        EmitDeprecationWarning(program, unit, s, span, g.m_Name, *k_Info, &g);
    }
}
void WarnFieldDeprecated(const Program& program, const Unit& unit, Source& s, const Structure& structure,
                         size_t fieldIdx, Span span)
{
    const Structure& base = structure.m_InstanceOf ? *structure.m_InstanceOf : structure;
    if (fieldIdx >= base.m_Fields.size())
    {
        return;
    }
    const auto& fld = base.m_Fields[fieldIdx];
    if (const auto k_Info = FindDeprecation(fld.m_Annotations))
    {
        EmitDeprecationWarning(program, unit, s, span, base.m_Name + "." + fld.m_Name, *k_Info, &fld);
    }
}

} // namespace Agni
