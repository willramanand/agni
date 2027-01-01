#include "lint/UnitRules.hpp"

#include "diagnostics/Diagnostic.hpp"
#include "lint/SourceIndex.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/Unit.hpp"
#include "source/SourceFile.hpp"

#include <algorithm>
#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Agni
{

auto SpanIsInactive(const std::vector<Span>& mergedInactive, Span s) -> bool
{
    if (s.m_Start >= s.m_End || mergedInactive.empty())
    {
        return false;
    }
    const auto k_It = std::upper_bound(mergedInactive.begin(), mergedInactive.end(), s.m_Start,
                                       [](size_t pos, Span span)
                                       {
                                           return pos < span.m_Start;
                                       });
    if (k_It == mergedInactive.begin())
    {
        return false;
    }
    const Span k_Prev = *(k_It - 1);
    return k_Prev.m_Start <= s.m_Start && s.m_End <= k_Prev.m_End;
}

auto IdiomRule(Idiom id) -> const DiagnosticRules::Rule&
{
    static constexpr DiagnosticRules::Rule k_Entries[] = {
#define AGNI_IDIOM(enumName, name, code, severity, description) {#code, "conservative", #name},
#include "lint_idioms.def"
#include "lint_quality.def"
#undef AGNI_IDIOM
    };
    return k_Entries[static_cast<size_t>(id) - static_cast<size_t>(Idiom::LastCoreRule) - 1];
}

void UnitRules::Invalid(Span span, std::string message)
{
    const auto& rule = DiagnosticRules::k_InvalidLintDirective;
    Diagnostic d;
    d.m_Code = rule.m_Code;
    d.m_Message = std::move(message);
    d.m_Span = span;
    d.m_Location = m_Source.Locate(span);
    d.m_LintLevel = LintLevel::Error;
    d.m_Facts.emplace(rule.m_Kind, rule.m_Name, "allow");
    m_Out.push_back(std::move(d));
}

void UnitRules::Directives()
{
    if (!m_Index.m_Structured)
    {
        return;
    }
    const std::string_view k_Text = m_Source.m_Text;
    // Work upwards so adjacent directives for distinct rules share one target.
    size_t next = k_Text.size();
    size_t target = k_Text.size();
    for (auto it = m_Index.m_Comments.rbegin(); it != m_Index.m_Comments.rend(); ++it)
    {
        const Span k_Span = *it;
        const auto k_Comment = TextOf(m_Source, k_Span);
        if (!IsLintDirective(k_Comment))
        {
            continue;
        }
        const auto k_Body = StripSpace(k_Comment.substr(2));
        // Checked independently by the existing deprecation checker.
        if (k_Body == "agni:allow(W0937)")
        {
            const size_t k_Line = LineStartOf(k_Text, k_Span.m_Start);
            const size_t k_Pos = k_Span.m_End == k_Text.size() ? std::string_view::npos
                                                               : k_Text.find_first_not_of(" \t\r", k_Span.m_End + 1);
            if (LineIsBlank(k_Text.substr(k_Line, k_Span.m_Start - k_Line)) && k_Pos != std::string_view::npos &&
                k_Text[k_Pos] != '\n')
            {
                if (k_Pos != next)
                {
                    target = k_Pos;
                }
                next = k_Span.m_Start;
            }
            continue;
        }
        constexpr std::string_view k_Prefix = "agni:allow(";
        const size_t k_Close = k_Body.find(')');
        const auto k_Suffix =
            k_Close == std::string_view::npos ? std::string_view{} : StripSpace(k_Body.substr(k_Close + 1));
        const auto k_Reason = k_Suffix.starts_with('-') ? StripSpace(k_Suffix.substr(1)) : std::string_view{};
        const size_t k_Line = LineStartOf(k_Text, k_Span.m_Start);
        if (!LineIsBlank(k_Text.substr(k_Line, k_Span.m_Start - k_Line)) || !k_Body.starts_with(k_Prefix) ||
            k_Close == std::string_view::npos || k_Close <= k_Prefix.size() || (!k_Suffix.empty() && k_Reason.empty()))
        {
            Invalid(k_Span, "malformed lint exception; use a separate line: "
                            "// agni:allow(rule.name) - reason");
            continue;
        }
        const auto k_Key = k_Body.substr(k_Prefix.size(), k_Close - k_Prefix.size());
        // Only these historical codes identified one of the configurable checks.
        // W0922 also diagnoses std facades and W0928 once covered other findings.
        const bool k_Legacy = k_Key == "W0938" || k_Key == "W0939";
        const auto k_Name = k_Legacy ? LintRuleName(k_Key) : k_Key;
        if (!IsLintRule(k_Name))
        {
            Invalid(k_Span, "unknown lint rule `" + std::string(k_Name) + "` in agni:allow");
            continue;
        }
        const auto k_Level = m_Policy.Level(k_Name);
        const auto k_Label = "exception for `" + std::string(k_Name) + "`";
        if (k_Level == LintLevel::Forbid)
        {
            Invalid(k_Span, k_Label + " is forbidden by " + m_Policy.Origin(k_Name));
            continue;
        }
        if (k_Level == LintLevel::Error && k_Reason.empty())
        {
            Invalid(k_Span, k_Label + " requires a nonempty reason after `-`");
            continue;
        }
        const size_t k_Pos = k_Span.m_End == k_Text.size() ? std::string_view::npos
                                                           : k_Text.find_first_not_of(" \t\r", k_Span.m_End + 1);
        if (k_Level == LintLevel::Off || k_Pos == std::string_view::npos || k_Text[k_Pos] == '\n')
        {
            Invalid(k_Span, "stale " + k_Label +
                                (k_Level == LintLevel::Off ? " because the rule is off"
                                                           : " without an adjacent declaration or statement"));
            continue;
        }
        if (k_Pos != next)
        {
            target = k_Pos;
        }
        next = k_Span.m_Start;
        auto& at = m_Exceptions[target];
        if (std::ranges::any_of(at,
                                [&](const Exception& ex)
                                {
                                    return ex.m_Rule == k_Name;
                                }))
        {
            Invalid(k_Span, "duplicate " + k_Label);
            continue;
        }
        at.push_back({k_Span, k_Name, k_Reason, k_Legacy});
    }
}

auto UnitRules::Preview(std::string_view name, std::string_view reason) -> std::string
{
    std::string text = "// agni:allow(" + std::string(name) + ")";
    if (!reason.empty())
    {
        text += " - ";
        text += reason;
    }
    return text;
}

auto UnitRules::Allow(std::string_view name, Span site) -> bool
{
    if (m_Exceptions.empty() || site.m_Start >= site.m_End)
    {
        return false;
    }
    if (const auto k_Found = m_Exceptions.find(site.m_Start); k_Found != m_Exceptions.end())
    {
        for (auto& ex : k_Found->second)
        {
            if (ex.m_Rule == name)
            {
                // A migration preview never supplies a reason or grants an exception.
                if (ex.m_LegacyCode && !ex.m_Used)
                {
                    Invalid(ex.m_Comment, "obsolete lint code; review this replacement: " + Preview(name, ex.m_Reason));
                }
                ex.m_Used = true;
                return !ex.m_LegacyCode;
            }
        }
    }
    return false;
}

void UnitRules::Finish()
{
    for (const auto& [k_Unused, k_Group] : m_Exceptions)
    {
        for (const auto& ex : k_Group)
        {
            if (!ex.m_Used)
            {
                Invalid(ex.m_Comment, "unused exception for `" + std::string(ex.m_Rule) +
                                          "`; no matching finding on the next declaration or statement");
            }
        }
    }
}

// Bare allow(CODE) remains ordinary prose. Offer guidance on the actual error
// only when a separate, adjacent comment has an unambiguous intent.
void UnitRules::MigrationNote(Diagnostic& d, const Rule& rule, Span site) const
{
    const std::string_view k_Text = m_Source.m_Text;
    const size_t k_Start = LineStartOf(k_Text, site.m_Start);
    if (k_Start == 0 || !LineIsBlank(k_Text.substr(k_Start, site.m_Start - k_Start)))
    {
        return;
    }
    const size_t k_Prior = LineStartOf(k_Text, k_Start - 1);
    const auto k_Line = StripSpace(k_Text.substr(k_Prior, k_Start - 1 - k_Prior));
    if (!k_Line.starts_with("//"))
    {
        return;
    }
    const auto k_Body = StripSpace(k_Line.substr(2));
    const std::string k_Old = "allow(" + d.m_Code + ")";
    if (!k_Body.starts_with(k_Old))
    {
        return;
    }
    const auto k_Rest = StripSpace(k_Body.substr(k_Old.size()));
    const auto k_Reason = k_Rest.starts_with('-') ? StripSpace(k_Rest.substr(1)) : std::string_view{};
    if (!k_Rest.empty() && k_Reason.empty())
    {
        return;
    }
    if (!d.m_Facts)
    {
        return;
    }
    if (d.m_LintLevel == LintLevel::Forbid)
    {
        d.m_Facts->m_Notes.push_back(k_Old + " cannot override a forbidden rule.");
    }
    else if (k_Reason.empty())
    {
        d.m_Facts->m_Notes.push_back(k_Old + " needs the rule name `" + rule.m_Name +
                                     "` and an explicit reason to request an exception.");
    }
    else
    {
        d.m_Facts->m_Notes.push_back("Review this replacement for " + k_Old + ": " + Preview(rule.m_Name, k_Reason));
    }
}

void UnitRules::Report(Diagnostic d, const Rule& rule, LintLevel level, Span site, Span owner)
{
    if (level == LintLevel::Off || Allow(rule.m_Name, site) || Allow(rule.m_Name, owner))
    {
        return;
    }
    d.m_Code = rule.m_Code;
    d.m_LintLevel = level;
    d.m_Location = m_Source.Locate(d.m_Span);
    if (m_Policy.m_Configured)
    {
        d.m_Facts.emplace(rule.m_Kind, rule.m_Name, "lint");
        if (level == LintLevel::Forbid)
        {
            d.m_Message += " (forbidden by " + m_Policy.Origin(rule.m_Name) + ")";
        }
        if (level >= LintLevel::Error && (d.m_Code == "W0938" || d.m_Code == "W0939"))
        {
            MigrationNote(d, rule, site);
        }
    }
    m_Out.push_back(std::move(d));
}

auto LintTargets::Find(const Program& program, const Expr& call) -> const LintTargets::Target*
{
    if (call.m_Kind != Expr::Kind::Call || (call.m_LinkName.Empty() && !call.m_InstanceCall))
    {
        return nullptr;
    }
    if (!m_Indexed)
    {
        for (const auto& u : program.m_Units)
        {
            for (const auto& f : u->m_Module.m_Functions)
            {
                if (f.m_Poisoned || f.m_PartialBody || f.m_Placeholder || f.m_Instance || f.m_Closure ||
                    f.m_CAbi != Function::CAbi::None)
                {
                    continue;
                }
                const Target k_Target{u.get(), &f};
                if (!f.m_LinkName.empty())
                {
                    auto [it, fresh] = m_Direct.emplace(f.m_LinkName, k_Target);
                    if (!fresh)
                    {
                        it->second.m_Function = nullptr;
                    }
                }
                if (!f.m_Generics.empty())
                {
                    m_Templates.emplace(&f, k_Target);
                }
            }
        }
        m_Indexed = true;
    }
    if (call.m_InstanceCall)
    {
        const auto k_It = m_Templates.find(call.m_InstanceCall->m_Generic);
        return k_It == m_Templates.end() ? nullptr : &k_It->second;
    }
    const auto k_It = m_Direct.find(call.m_LinkName.Str());
    return k_It == m_Direct.end() || !k_It->second.m_Function ? nullptr : &k_It->second;
}

} // namespace Agni
