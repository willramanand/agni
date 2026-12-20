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

namespace Agni {

bool span_is_inactive(const std::vector<Span>& merged_inactive, Span s) {
    if (s.m_Start >= s.m_End || merged_inactive.empty()) {
        return false;
    }
    const auto it = std::upper_bound(merged_inactive.begin(), merged_inactive.end(), s.m_Start,
                                     [](size_t pos, Span span) { return pos < span.m_Start; });
    if (it == merged_inactive.begin()) {
        return false;
    }
    const Span prev = *(it - 1);
    return prev.m_Start <= s.m_Start && s.m_End <= prev.m_End;
}

const diagnostic_rules::Rule& idiom_rule(Idiom id) {
    static constexpr diagnostic_rules::Rule entries[] = {
#define AGNI_IDIOM(name, code, severity, description) {#code, "conservative", #name},
#include "lint_idioms.def"
#include "lint_quality.def"
#undef AGNI_IDIOM
    };
    return entries[static_cast<size_t>(id) - static_cast<size_t>(Idiom::LastCoreRule) - 1];
}

void UnitRules::invalid(Span span, std::string message) {
    const auto& rule = diagnostic_rules::invalid_lint_directive;
    Diagnostic d;
    d.m_Code = rule.code;
    d.m_Message = std::move(message);
    d.m_Span = span;
    d.m_Location = source.Locate(span);
    d.m_LintLevel = LintLevel::Error;
    d.m_Facts.emplace(rule.kind, rule.name, "allow");
    out.push_back(std::move(d));
}

void UnitRules::directives() {
    if (!index.structured) {
        return;
    }
    const std::string_view text = source.m_Text;
    // Work upwards so adjacent directives for distinct rules share one target.
    size_t next = text.size(), target = text.size();
    for (auto it = index.comments.rbegin(); it != index.comments.rend(); ++it) {
        const Span span = *it;
        const auto comment = text_of(source, span);
        if (!is_lint_directive(comment)) {
            continue;
        }
        const auto body = strip_space(comment.substr(2));
        // Checked independently by the existing deprecation checker.
        if (body == "agni:allow(W0937)") {
            continue;
        }
        constexpr std::string_view prefix = "agni:allow(";
        const size_t close = body.find(')');
        const auto suffix = close == std::string_view::npos
                                ? std::string_view{}
                                : strip_space(body.substr(close + 1));
        const auto reason =
            suffix.starts_with('-') ? strip_space(suffix.substr(1)) : std::string_view{};
        const size_t line = line_start_of(text, span.m_Start);
        if (!line_is_blank(text.substr(line, span.m_Start - line)) || !body.starts_with(prefix) ||
            close == std::string_view::npos || close <= prefix.size() ||
            (!suffix.empty() && reason.empty())) {
            invalid(span, "malformed lint exception; use a separate line: "
                          "// agni:allow(rule.name) - reason");
            continue;
        }
        const auto key = body.substr(prefix.size(), close - prefix.size());
        // Only these historical codes identified one of the configurable checks.
        // W0922 also diagnoses std facades and W0928 once covered other findings.
        const bool legacy = key == "W0938" || key == "W0939";
        const auto name = legacy ? lint_rule_name(key) : key;
        if (!is_lint_rule(name)) {
            invalid(span, "unknown lint rule `" + std::string(name) + "` in agni:allow");
            continue;
        }
        const auto level = policy.level(name);
        const auto label = "exception for `" + std::string(name) + "`";
        if (level == LintLevel::Forbid) {
            invalid(span, label + " is forbidden by " + policy.origin(name));
            continue;
        }
        if (level == LintLevel::Error && reason.empty()) {
            invalid(span, label + " requires a nonempty reason after `-`");
            continue;
        }
        const size_t pos = span.m_End == text.size()
                               ? std::string_view::npos
                               : text.find_first_not_of(" \t\r", span.m_End + 1);
        if (level == LintLevel::Off || pos == std::string_view::npos || text[pos] == '\n') {
            invalid(span, "stale " + label +
                              (level == LintLevel::Off
                                   ? " because the rule is off"
                                   : " without an adjacent declaration or statement"));
            continue;
        }
        if (pos != next) {
            target = pos;
        }
        next = span.m_Start;
        auto& at = exceptions[target];
        if (std::ranges::any_of(at, [&](const Exception& ex) { return ex.rule == name; })) {
            invalid(span, "duplicate " + label);
            continue;
        }
        at.push_back({span, name, reason, legacy});
    }
}

std::string UnitRules::preview(std::string_view name, std::string_view reason) {
    std::string text = "// agni:allow(" + std::string(name) + ")";
    if (!reason.empty()) {
        text += " - ";
        text += reason;
    }
    return text;
}

bool UnitRules::allow(std::string_view name, Span site) {
    if (exceptions.empty() || site.m_Start >= site.m_End) {
        return false;
    }
    if (auto found = exceptions.find(site.m_Start); found != exceptions.end()) {
        for (auto& ex : found->second) {
            if (ex.rule == name) {
                // A migration preview never supplies a reason or grants an exception.
                if (ex.legacy_code && !ex.used) {
                    invalid(ex.comment, "obsolete lint code; review this replacement: " +
                                            preview(name, ex.reason));
                }
                ex.used = true;
                return !ex.legacy_code;
            }
        }
    }
    return false;
}

void UnitRules::finish() {
    for (const auto& [_, group] : exceptions) {
        for (const auto& ex : group) {
            if (!ex.used) {
                invalid(ex.comment,
                        "unused exception for `" + std::string(ex.rule) +
                            "`; no matching finding on the next declaration or statement");
            }
        }
    }
}

// Bare allow(CODE) remains ordinary prose. Offer guidance on the actual error
// only when a separate, adjacent comment has an unambiguous intent.
void UnitRules::migration_note(Diagnostic& d, const Rule& rule, Span site) const {
    const std::string_view text = source.m_Text;
    const size_t start = line_start_of(text, site.m_Start);
    if (start == 0 || !line_is_blank(text.substr(start, site.m_Start - start))) {
        return;
    }
    const size_t prior = line_start_of(text, start - 1);
    const auto line = strip_space(text.substr(prior, start - 1 - prior));
    if (!line.starts_with("//")) {
        return;
    }
    const auto body = strip_space(line.substr(2));
    const std::string old = "allow(" + d.m_Code + ")";
    if (!body.starts_with(old)) {
        return;
    }
    const auto rest = strip_space(body.substr(old.size()));
    const auto reason =
        rest.starts_with('-') ? strip_space(rest.substr(1)) : std::string_view{};
    if (!rest.empty() && reason.empty()) {
        return;
    }
    if (d.m_LintLevel == LintLevel::Forbid) {
        d.m_Facts->m_Notes.push_back(old + " cannot override a forbidden rule.");
    } else if (reason.empty()) {
        d.m_Facts->m_Notes.push_back(old + " needs the rule name `" + rule.name +
                                 "` and an explicit reason to request an exception.");
    } else {
        d.m_Facts->m_Notes.push_back("Review this replacement for " + old + ": " +
                                 preview(rule.name, reason));
    }
}

void UnitRules::report(Diagnostic d, const Rule& rule, LintLevel level, Span site, Span owner) {
    if (level == LintLevel::Off || allow(rule.name, site) || allow(rule.name, owner)) {
        return;
    }
    d.m_Code = rule.code;
    d.m_LintLevel = level;
    d.m_Location = source.Locate(d.m_Span);
    if (policy.configured) {
        d.m_Facts.emplace(rule.kind, rule.name, "lint");
        if (level == LintLevel::Forbid) {
            d.m_Message += " (forbidden by " + policy.origin(rule.name) + ")";
        }
        if (level >= LintLevel::Error && (d.m_Code == "W0938" || d.m_Code == "W0939")) {
            migration_note(d, rule, site);
        }
    }
    out.push_back(std::move(d));
}

const LintTargets::Target* LintTargets::find(const Program& program, const Expr& call) {
    if (call.m_Kind != Expr::Kind::Call || (call.m_LinkName.Empty() && !call.m_InstanceCall)) {
        return nullptr;
    }
    if (!indexed) {
        for (const auto& u : program.m_Units) {
            for (const auto& f : u->m_Module.m_Functions) {
                if (f.m_Poisoned || f.m_PartialBody || f.m_Placeholder || f.m_Instance || f.m_Closure ||
                    f.m_CAbi != Function::CAbi::None) {
                    continue;
                }
                Target target{u.get(), &f};
                if (!f.m_LinkName.empty()) {
                    auto [it, fresh] = direct.emplace(f.m_LinkName, target);
                    if (!fresh) {
                        it->second.function = nullptr;
                    }
                }
                if (!f.m_Generics.empty()) {
                    templates.emplace(&f, target);
                }
            }
        }
        indexed = true;
    }
    if (call.m_InstanceCall) {
        auto it = templates.find(call.m_InstanceCall->m_Generic);
        return it == templates.end() ? nullptr : &it->second;
    }
    auto it = direct.find(call.m_LinkName.Str());
    return it == direct.end() || !it->second.function ? nullptr : &it->second;
}

} // namespace Agni
