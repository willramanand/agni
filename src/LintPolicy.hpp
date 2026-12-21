#pragma once
#include "diagnostics/Diagnostic.hpp"
#include "model/Program.hpp"
#include "source/PackagePlan.hpp"
#include "source/SourceFile.hpp"

#include <array>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Agni
{
enum class Idiom : size_t
{
    LastCoreRule = 7,
#define AGNI_IDIOM(enumName, name, code, severity, description) enumName,
#include "lint_idioms.def"
#include "lint_quality.def"
#undef AGNI_IDIOM
    Count
};
enum class LintProfile
{
    Recommended,
    Strict,
    FirstParty
};
struct LintPolicy
{
    LintProfile m_Profile = LintProfile::Recommended;
    bool m_Configured = false;
    [[nodiscard]]
    auto BuildChecks() const -> bool
    {
        return m_Profile != LintProfile::Recommended;
    }
    std::filesystem::path m_Root, m_Member;
    bool m_Generated = false;
    struct Setting
    {
        LintLevel m_Level = LintLevel::Warn;
        std::string m_Origin;
    };
    std::array<Setting, static_cast<size_t>(Idiom::Count)> m_Settings;
    [[nodiscard]]
    auto Level(std::string_view rule) const -> LintLevel;
    [[nodiscard]]
    auto Origin(std::string_view rule) const -> std::string;
};
auto IsLintRule(std::string_view name) -> bool;
auto LintRuleName(std::string_view code) -> std::string_view;
class LintResolver
{
    struct State;
    std::shared_ptr<State> m_State;

public:
    explicit LintResolver(const std::filesystem::path& packageRoot = {}, std::string_view generatedTree = {});
    auto TryResolve(const std::filesystem::path& file) -> std::expected<const LintPolicy*, std::string>;
};
[[nodiscard]]
auto TryLintWithPolicy(const Program& program, const Source* only, bool checkFormat, const SourcePlan* plan,
                       std::string_view generatedTree = {}) -> std::expected<std::vector<Diagnostic>, std::string>;
void CheckLintFormat(const Source& source, const LintPolicy& policy, std::vector<Diagnostic>& out);
auto DescribeLintPolicy(const LintPolicy& policy, const std::filesystem::path& file, bool json)
    -> std::expected<std::string, std::string>;
} // namespace Agni
