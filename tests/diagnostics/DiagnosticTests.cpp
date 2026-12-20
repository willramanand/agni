#include "diagnostics/Diagnostic.hpp"

#include <string>
#include <type_traits>
#include <vector>

#include "diagnostic_related.hpp"

static_assert(std::is_aggregate_v<Agni::Diagnostic>);

bool CheckDiagnosticRecords() {
  const Agni::Location site{"unit.agni", {2, 5}, {1, 3}, {1, 6}};
  Agni::Diagnostic error{"E0100", "unknown name", site.bytes, site};
  if (error.sequence != 0 || error.lint_level != Agni::LintLevel::Warn ||
      error.edit_range(site.bytes).start != 2) {
    return false;
  }
  error.fix_range = {1, 6};
  const auto edit = error.edit_range(site.bytes);
  if (edit.start != 1 || edit.end != 6) {
    return false;
  }

  // Legacy notes and structured origins can describe the same location.
  error.related.emplace_back(site, "here");
  error.facts.emplace();
  error.facts->origin.push_back({"declaration", site, "here"});
  error.facts->origin.push_back({"use", site, "also here"});
  const auto messages = [&](bool structured) {
    std::vector<std::string> result;
    Agni::for_each_related(
        error, structured,
        [&](const auto&, const auto& text) { result.push_back(text); });
    return result;
  };
  return messages(false) == std::vector<std::string>{"here"} &&
         messages(true) == std::vector<std::string>{"here", "also here"};
}
