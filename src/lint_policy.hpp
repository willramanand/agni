#pragma once
#include "diagnostics/diagnostic.h"
#include "model/program.h"
#include "source/package_plan.h"
#include "source/source_file.h"

#include <array>
#include <expected>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace crux {
enum class Idiom : size_t {
    LastCoreRule = 7,
#define AGNI_IDIOM(name, code, severity, description) name,
#include "lint_idioms.def"
#include "lint_quality.def"
#undef AGNI_IDIOM
    Count
};
enum class LintProfile { Recommended, Strict, FirstParty };
struct LintPolicy {
    LintProfile profile = LintProfile::Recommended;
    bool configured = false;
    bool build_checks() const {
        return profile != LintProfile::Recommended;
    }
    std::filesystem::path root, member;
    bool generated = false;
    struct Setting {
        LintLevel level = LintLevel::Warn;
        std::string origin;
    };
    std::array<Setting, static_cast<size_t>(Idiom::Count)> settings;
    LintLevel level(std::string_view rule) const;
    std::string origin(std::string_view rule) const;
};
bool is_lint_rule(std::string_view name);
std::string_view lint_rule_name(std::string_view code);
class LintResolver {
    struct State;
    std::shared_ptr<State> state;

  public:
    explicit LintResolver(const std::filesystem::path& package_root = {},
                          std::string_view generated_tree = {});
    std::expected<const LintPolicy*, std::string> try_resolve(
        const std::filesystem::path& file);
};
[[nodiscard]] std::expected<std::vector<Diagnostic>, std::string> try_lint_with_policy(
    const Program& program, const Source* only, bool check_format, const SourcePlan* plan,
    std::string_view generated_tree = {});
// Wave R6: remove once cli/lsp use try_lint_with_policy
std::vector<Diagnostic> lint_with_policy(const Program& program, const Source* only,
                                         bool check_format, const SourcePlan* plan,
                                         std::string_view generated_tree = {});
void check_lint_format(const Source& source, const LintPolicy& policy,
                       std::vector<Diagnostic>& out);
std::expected<std::string, std::string> describe_lint_policy(
    const LintPolicy& policy, const std::filesystem::path& file, bool json);
} // namespace crux
