#pragma once

#include "DiagnosticRules.hpp"
#include "LintPolicy.hpp"
#include "source/Span.hpp"

#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Agni
{

struct Diagnostic;
struct Expr;
struct Function;
struct Program;
struct Source;
struct SourceIndex;
struct Unit;

namespace DiagnosticRules
{
inline constexpr Rule k_RedundantConversion{"W0921", "proven", "redundant_conversion"};
inline constexpr Rule k_UnusedPrivateDeclaration{"W0927", "conservative", "unused_private_declaration"};
inline constexpr Rule k_UnexplainedErrorDiscard{"W0928", "conservative", "unexplained_error_discard"};
} // namespace DiagnosticRules

inline auto PermitsProse(LintLevel level) -> bool
{
    return level == LintLevel::Warn || level == LintLevel::Info;
}

auto SpanIsInactive(const std::vector<Span>& mergedInactive, Span s) -> bool;

auto IdiomRule(Idiom id) -> const DiagnosticRules::Rule&;

// Bind a directive to a source offset first, then to the declaration or immediate
// statement encountered by the checked AST walk. Never search neighboring lines when
// deciding whether a particular finding has an exception.
struct UnitRules
{
    using Rule = DiagnosticRules::Rule;
    const LintPolicy& m_Policy;
    const Source& m_Source;
    const SourceIndex& m_Index;
    std::vector<Diagnostic>& m_Out;
    const LintLevel k_Recursion = m_Policy.Level(DiagnosticRules::k_DirectRecursion.m_Name);
    const LintLevel k_Unsafe = m_Policy.Level(DiagnosticRules::k_ExplicitUnsafeBlock.m_Name);
    const LintLevel k_Imports = m_Policy.Level(DiagnosticRules::k_UnusedImport.m_Name);
    const LintLevel k_Discard = m_Policy.Level(DiagnosticRules::k_NeedlessDiscard.m_Name);
    const LintLevel k_UnusedPrivate = m_Policy.Level(DiagnosticRules::k_UnusedPrivateDeclaration.m_Name);
    const LintLevel k_Conversion = m_Policy.Level(DiagnosticRules::k_RedundantConversion.m_Name);
    const LintLevel k_ErrorDiscard = m_Policy.Level(DiagnosticRules::k_UnexplainedErrorDiscard.m_Name);
    const LintLevel k_Move = m_Policy.Level(DiagnosticRules::k_RedundantReturnMove.m_Name);

    std::vector<const Unit*> m_UnusedModules = {};
    struct Exception
    {
        Span m_Comment;
        std::string_view m_Rule;
        std::string_view m_Reason;
        bool m_LegacyCode;
        bool m_Used = false;
    };
    std::map<size_t, std::vector<Exception>> m_Exceptions = {};

    void Invalid(Span span, std::string message);
    void Directives();
    static auto Preview(std::string_view name, std::string_view reason) -> std::string;
    auto Allow(std::string_view name, Span site) -> bool;
    void Finish();
    void MigrationNote(Diagnostic& d, const Rule& rule, Span site) const;
    void Report(Diagnostic d, const Rule& rule, LintLevel level, Span site, Span owner = {});
};

// One lazy declaration index per lint request. Key calls by checker-assigned link
// identity or template address, never by a spelling in the caller.
struct LintTargets
{
    struct Target
    {
        const Unit* m_Owner;
        const Function* m_Function;
    };
    std::unordered_map<std::string_view, Target> m_Direct;
    std::unordered_map<const Function*, Target> m_Templates;
    bool m_Indexed = false;

    auto Find(const Program& program, const Expr& call) -> const Target*;
};

} // namespace Agni
