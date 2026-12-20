#pragma once

#include "diagnostic_rules.hpp"
#include "lint_policy.hpp"
#include "source/Span.hpp"

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Agni {

struct Diagnostic;
struct Expr;
struct Function;
struct Program;
struct Source;
struct SourceIndex;
struct Unit;

namespace DiagnosticRules {
inline constexpr Rule redundant_conversion{"W0921", "proven", "redundant_conversion"};
inline constexpr Rule unused_private_declaration{"W0927", "conservative",
                                                 "unused_private_declaration"};
inline constexpr Rule unexplained_error_discard{"W0928", "conservative",
                                                "unexplained_error_discard"};
} // namespace DiagnosticRules

inline bool permits_prose(LintLevel level) {
    return level == LintLevel::Warn || level == LintLevel::Info;
}

bool span_is_inactive(const std::vector<Span>& merged_inactive, Span s);

const DiagnosticRules::Rule& idiom_rule(Idiom id);

// Bind a directive to a source offset first, then to the declaration or immediate
// statement encountered by the checked AST walk. Never search neighboring lines when
// deciding whether a particular finding has an exception.
struct UnitRules {
    using Rule = DiagnosticRules::Rule;
    const LintPolicy& policy;
    const Source& source;
    const SourceIndex& index;
    std::vector<Diagnostic>& out;
    const LintLevel recursion = policy.level(DiagnosticRules::direct_recursion.name);
    const LintLevel unsafe = policy.level(DiagnosticRules::explicit_unsafe_block.name);
    const LintLevel imports = policy.level(DiagnosticRules::unused_import.name);
    const LintLevel discard = policy.level(DiagnosticRules::needless_discard.name);
    const LintLevel unused_private =
        policy.level(DiagnosticRules::unused_private_declaration.name);
    const LintLevel conversion = policy.level(DiagnosticRules::redundant_conversion.name);
    const LintLevel error_discard = policy.level(DiagnosticRules::unexplained_error_discard.name);
    const LintLevel move = policy.level(DiagnosticRules::redundant_return_move.name);

    std::vector<const Unit*> unused_modules = {};
    struct Exception {
        Span comment;
        std::string_view rule;
        std::string_view reason;
        bool legacy_code;
        bool used = false;
    };
    std::map<size_t, std::vector<Exception>> exceptions = {};

    void invalid(Span span, std::string message);
    void directives();
    static std::string preview(std::string_view name, std::string_view reason);
    bool allow(std::string_view name, Span site);
    void finish();
    void migration_note(Diagnostic& d, const Rule& rule, Span site) const;
    void report(Diagnostic d, const Rule& rule, LintLevel level, Span site, Span owner = {});
};

// One lazy declaration index per lint request. Key calls by checker-assigned link
// identity or template address, never by a spelling in the caller.
struct LintTargets {
    struct Target {
        const Unit* owner;
        const Function* function;
    };
    std::unordered_map<std::string_view, Target> direct;
    std::unordered_map<const Function*, Target> templates;
    bool indexed = false;

    const Target* find(const Program& program, const Expr& call);
};

} // namespace Agni
