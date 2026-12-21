#include "cli/FixCommand.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <iostream>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

#include "cli/CompilerInputs.hpp"
#include "cli/ProjectOptions.hpp"
#include "cli/ProjectReport.hpp"
#include "diagnostic_render.hpp"
#include "diagnostic_rules.hpp"
#include "lint_policy.hpp"
#include "package/Error.hpp"
#include "package/Features.hpp"
#include "package/PackageGraph.hpp"
#include "platform/Environment.hpp"
#include "platform/Files.hpp"
#include "platform/Subprocess.hpp"
#include "protocol/Json.hpp"
#include "source/SourceLimits.hpp"
#include "target.hpp"

namespace Agni::cli {
namespace fs = std::filesystem;

namespace {
struct FixEdit {
  std::size_t start = 0;
  std::size_t end = 0;
  std::size_t line = 0;
  std::size_t column = 0;
  std::string replacement;
  std::string original_sha256;
  std::string code;
  std::string message;
  std::string rule;
  std::string migration_id;
  std::size_t fix_id = 0;
  std::size_t edit_index = 0;
};
std::vector<fs::path> DependencyRoots(const Project::Graph& graph,
                                      const fs::path& norm_root) {
  std::vector<fs::path> roots;
  for (const auto& [id, pkg] : graph.m_Packages) {
    if (id == graph.m_Entry || pkg.m_Root.empty()) {
      continue;
    }
    std::error_code ec;
    const auto canon = fs::weakly_canonical(pkg.m_Root, ec);
    if (ec || canon == norm_root) {
      continue;
    }
    const auto rel = canon.lexically_relative(norm_root);
    if (!rel.empty() && *rel.begin() != "..") {
      roots.push_back(canon);
    }
  }
  return roots;
}
std::expected<std::optional<std::pair<fs::path, std::string>>, Project::Error>
ResolveFixTargetPath(const fs::path& root, const fs::path& norm_root_raw,
                     const fs::path& norm_root,
                     const std::vector<fs::path>& excluded_roots,
                     const std::string& raw_file) {
  const fs::path input_path(raw_file);
  std::error_code ec;
  const auto abs_input = fs::absolute(input_path, ec);
  if (ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot resolve fix target path"));
  }
  const fs::path raw_abs = abs_input.lexically_normal();
  const fs::path raw_rel_raw = raw_abs.lexically_relative(norm_root_raw);
  const fs::path raw_rel_canon = raw_abs.lexically_relative(norm_root);
  if (!raw_rel_raw.empty() && *raw_rel_raw.begin() != "..") {
    if (const auto ok =
            Agni::TryRequireNoLinks(root, raw_rel_raw, "fix target source");
        !ok) {
      return std::unexpected(Project::Error("PKG0002", ok.error()));
    }
  } else if (!raw_rel_canon.empty() && *raw_rel_canon.begin() != "..") {
    if (const auto ok =
            Agni::TryRequireNoLinks(root, raw_rel_canon, "fix target source");
        !ok) {
      return std::unexpected(Project::Error("PKG0002", ok.error()));
    }
  }
  const auto abs_file = fs::weakly_canonical(input_path, ec);
  if (ec) {
    return std::optional<std::pair<fs::path, std::string>>(std::nullopt);
  }
  const auto rel = abs_file.lexically_relative(norm_root);
  if (rel.empty() || *rel.begin() == "..") {
    return std::optional<std::pair<fs::path, std::string>>(std::nullopt);
  }
  for (const auto& dep_root : excluded_roots) {
    const auto dep_rel = abs_file.lexically_relative(dep_root);
    if (!dep_rel.empty() && *dep_rel.begin() != "..") {
      return std::optional<std::pair<fs::path, std::string>>(std::nullopt);
    }
  }
  if (const auto ok = Agni::TryRequireNoLinks(root, rel, "fix target source");
      !ok) {
    return std::unexpected(Project::Error("PKG0002", ok.error()));
  }
  return std::optional<std::pair<fs::path, std::string>>(
      std::pair<fs::path, std::string>{abs_file, rel.generic_string()});
}
void ApplyEmptyLineExpansion(const std::string& text,
                             std::vector<FixEdit>& kept) {
  for (std::size_t i = 0; i < kept.size(); ++i) {
    if (!kept[i].replacement.empty()) {
      continue;
    }
    std::size_t line_start = kept[i].start;
    while (line_start > 0 && text[line_start - 1] != '\n') {
      --line_start;
    }
    bool blank_before = true;
    for (std::size_t k = line_start; k < kept[i].start; ++k) {
      if (text[k] != ' ' && text[k] != '\t') {
        blank_before = false;
        break;
      }
    }
    std::size_t line_end_pos = kept[i].end;
    while (line_end_pos < text.size() &&
           (text[line_end_pos] == ' ' || text[line_end_pos] == '\t' ||
            text[line_end_pos] == '\r')) {
      ++line_end_pos;
    }
    const bool own_line_after =
        line_end_pos == text.size() || text[line_end_pos] == '\n';
    if (blank_before && own_line_after) {
      const std::size_t new_end =
          line_end_pos == text.size() ? line_end_pos : line_end_pos + 1;
      const bool ok_prev = i == 0 || line_start >= kept[i - 1].end;
      const bool ok_next = i + 1 == kept.size() || new_end <= kept[i + 1].start;
      if (ok_prev && ok_next) {
        kept[i].start = line_start;
        kept[i].end = new_end;
      }
    }
  }
}
std::string ApplyEditsInMemory(std::string updated,
                               const std::vector<FixEdit>& kept) {
  for (std::size_t i = kept.size(); i > 0; --i) {
    const auto& e = kept[i - 1];
    updated.replace(e.start, e.end - e.start, e.replacement);
  }
  return updated;
}
std::vector<std::pair<std::string_view, bool>> SplitDiffLines(
    std::string_view text) {
  std::vector<std::pair<std::string_view, bool>> lines;
  std::size_t pos = 0;
  while (pos < text.size()) {
    const std::size_t nl = text.find('\n', pos);
    if (nl == std::string_view::npos) {
      lines.emplace_back(text.substr(pos), false);
      break;
    }
    std::string_view line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }
    lines.emplace_back(line, true);
    pos = nl + 1;
  }
  return lines;
}
std::string BuildUnifiedDiff(std::string_view rel_path, std::string_view before,
                             std::string_view after) {
  if (before == after) {
    return {};
  }
  const auto old_lines = SplitDiffLines(before);
  const auto new_lines = SplitDiffLines(after);
  const std::size_t old_n = old_lines.size();
  const std::size_t new_n = new_lines.size();
  std::size_t prefix = 0;
  while (prefix < old_n && prefix < new_n &&
         old_lines[prefix] == new_lines[prefix]) {
    ++prefix;
  }
  std::size_t suffix = 0;
  while (prefix + suffix < old_n && prefix + suffix < new_n &&
         old_lines[old_n - 1 - suffix] == new_lines[new_n - 1 - suffix]) {
    ++suffix;
  }
  struct DiffOp {
    char kind;  // ' ', '-', '+'
    std::size_t old_idx;
    std::size_t new_idx;
  };
  std::vector<DiffOp> ops;
  ops.reserve(old_n + new_n);
  for (std::size_t i = 0; i < prefix; ++i) {
    ops.push_back({' ', i, i});
  }
  const std::size_t m = old_n - prefix - suffix;
  const std::size_t n = new_n - prefix - suffix;
  if (m > 0 || n > 0) {
    if ((m + 1) * (n + 1) <= 250000) {
      const std::size_t stride = n + 1;
      std::vector<std::uint32_t> dp((m + 1) * stride, 0);
      for (std::size_t i = m; i > 0; --i) {
        for (std::size_t j = n; j > 0; --j) {
          if (old_lines[prefix + i - 1] == new_lines[prefix + j - 1]) {
            dp[(i - 1) * stride + (j - 1)] = dp[i * stride + j] + 1;
          } else {
            dp[(i - 1) * stride + (j - 1)] =
                std::max(dp[i * stride + (j - 1)], dp[(i - 1) * stride + j]);
          }
        }
      }
      std::size_t i = 0, j = 0;
      while (i < m && j < n) {
        if (old_lines[prefix + i] == new_lines[prefix + j]) {
          ops.push_back({' ', prefix + i, prefix + j});
          ++i;
          ++j;
        } else if (dp[(i + 1) * stride + j] >= dp[i * stride + (j + 1)]) {
          ops.push_back({'-', prefix + i, prefix + j});
          ++i;
        } else {
          ops.push_back({'+', prefix + i, prefix + j});
          ++j;
        }
      }
      while (i < m) {
        ops.push_back({'-', prefix + i, prefix + j});
        ++i;
      }
      while (j < n) {
        ops.push_back({'+', prefix + i, prefix + j});
        ++j;
      }
    } else {
      for (std::size_t i = 0; i < m; ++i) {
        ops.push_back({'-', prefix + i, prefix});
      }
      for (std::size_t j = 0; j < n; ++j) {
        ops.push_back({'+', prefix + m, prefix + j});
      }
    }
  }
  for (std::size_t k = 0; k < suffix; ++k) {
    ops.push_back({' ', old_n - suffix + k, new_n - suffix + k});
  }
  std::ostringstream out;
  out << "--- a/" << rel_path << "\n+++ b/" << rel_path << '\n';
  constexpr std::size_t kContext = 3;
  std::size_t idx = 0;
  while (idx < ops.size()) {
    while (idx < ops.size() && ops[idx].kind == ' ') {
      ++idx;
    }
    if (idx == ops.size()) {
      break;
    }
    const std::size_t hunk_start = idx > kContext ? idx - kContext : 0;
    std::size_t hunk_end = idx;
    std::size_t tail_ctx = 0;
    while (idx < ops.size()) {
      if (ops[idx].kind != ' ') {
        hunk_end = idx + 1;
        tail_ctx = 0;
      } else {
        ++tail_ctx;
        if (tail_ctx > kContext * 2) {
          break;
        }
        if (tail_ctx <= kContext) {
          hunk_end = idx + 1;
        }
      }
      ++idx;
    }
    std::size_t old_count = 0, new_count = 0;
    for (std::size_t k = hunk_start; k < hunk_end; ++k) {
      if (ops[k].kind != '+') {
        ++old_count;
      }
      if (ops[k].kind != '-') {
        ++new_count;
      }
    }
    const std::size_t old_start =
        old_count == 0 ? ops[hunk_start].old_idx : ops[hunk_start].old_idx + 1;
    const std::size_t new_start =
        new_count == 0 ? ops[hunk_start].new_idx : ops[hunk_start].new_idx + 1;
    out << "@@ -" << old_start << ',' << old_count << " +" << new_start << ','
        << new_count << " @@\n";
    for (std::size_t k = hunk_start; k < hunk_end; ++k) {
      const auto& op = ops[k];
      const auto line =
          op.kind == '+' ? new_lines[op.new_idx] : old_lines[op.old_idx];
      out << op.kind << line.first << '\n';
      if (!line.second) {
        out << "\\ No newline at end of file\n";
      }
    }
  }
  return out.str();
}
std::string EditLabel(const FixEdit& e) {
  std::string tag = !e.rule.empty() ? e.rule : e.code;
  if (tag.empty()) {
    tag = "fix";
  }
  return tag + "@" + std::to_string(e.start) + ".." + std::to_string(e.end);
}
std::expected<void, Project::Error> RejectOverlappingFixes(
    const std::vector<FixEdit>& edits, const std::string& rel_str) {
  for (std::size_t i = 1; i < edits.size(); ++i) {
    const auto& prev = edits[i - 1];
    const auto& curr = edits[i];
    const bool overlaps = curr.start < prev.end;
    const bool same_insert = prev.start == prev.end && curr.start == curr.end &&
                             prev.start == curr.start;
    if (overlaps || same_insert) {
      return std::unexpected(
          Project::Error("PKG0011", "overlapping edits in " + rel_str + ": " +
                                        EditLabel(prev) + " conflicts with " +
                                        EditLabel(curr)));
    }
  }
  return {};
}
// NOLINTNEXTLINE(bugprone-exception-escape): std::map move allocates on MSVC
struct ParsedMigrationDiagnostics {
  std::map<fs::path, std::vector<FixEdit>> by_file;
  std::map<fs::path, std::string> rel_names;
  std::vector<DeferredMigrationItem> deferred;
  std::size_t machine_fix_groups = 0;
};
std::expected<ParsedMigrationDiagnostics, Project::Error>
CollectMigrationDiagnostics(const Agni::Protocol::Json& diagnostics,
                            const fs::path& root, const fs::path& norm_root,
                            const fs::path& norm_root_raw,
                            const std::vector<fs::path>& excluded_roots,
                            std::string_view migrate_target) {
  ParsedMigrationDiagnostics out;
  std::size_t next_fix_id = 1;
  std::set<std::tuple<std::string, std::size_t, std::size_t, std::string,
                      std::string>>
      seen_deferred;
  for (const auto& diag : diagnostics.Items()) {
    const auto code =
        diag.StringAt("code") ? *diag.StringAt("code") : std::string();
    const auto severity =
        diag.StringAt("severity") ? *diag.StringAt("severity") : std::string();
    const auto msg =
        diag.StringAt("message") ? *diag.StringAt("message") : std::string();
    const auto rule =
        diag.StringAt("rule") ? *diag.StringAt("rule") : std::string();
    const auto* explicit_mig = diag.StringAt("migration_id");
    const auto* guide =
        (explicit_mig && !explicit_mig->empty())
            ? Agni::DiagnosticRules::find_migration_guide(*explicit_mig)
            : Agni::DiagnosticRules::migration_guide_for(rule, code);
    const std::string diag_mig_id = (explicit_mig && !explicit_mig->empty())
                                        ? *explicit_mig
                                        : (guide ? guide->id() : std::string());
    if (migrate_target != "all" && diag_mig_id != migrate_target) {
      continue;
    }
    const auto* primary_span = diag.Get("primary_span");
    const auto primary_file_raw =
        (primary_span && primary_span->StringAt("file"))
            ? *primary_span->StringAt("file")
            : std::string();
    const std::size_t primary_line = static_cast<std::size_t>(
        primary_span ? primary_span->IntegerAt("start_line").value_or(0) : 0);
    const std::size_t primary_col = static_cast<std::size_t>(
        primary_span ? primary_span->IntegerAt("start_column").value_or(0) : 0);

    const auto* fixes = diag.Get("fixes");
    bool has_any_fix = false;
    bool has_review = false;
    if (fixes && fixes->IsArray()) {
      for (const auto& fix : fixes->Items()) {
        has_any_fix = true;
        const auto* applicability = fix.StringAt("applicability");
        if (applicability && *applicability == "requires_review") {
          has_review = true;
          continue;
        }
        if (!applicability || *applicability != "machine_applicable") {
          return std::unexpected(
              Project::Error("PKG0011",
                             "malformed diagnostic fix missing or "
                             "unsupported applicability for " +
                                 code));
        }
        const auto* edit_list = fix.Get("edits");
        if (!edit_list || !edit_list->IsArray() || edit_list->Items().empty()) {
          return std::unexpected(Project::Error(
              "PKG0011",
              "malformed machine_applicable fix without edits for " + code));
        }
        const std::size_t fix_id = next_fix_id++;
        std::size_t edit_idx = 0;
        struct PendingResolvedEdit {
          fs::path path;
          std::string rel;
          FixEdit edit;
        };
        std::vector<PendingResolvedEdit> pending_group;
        bool touched_workspace = false;
        bool skipped_external = false;
        for (const auto& edit : edit_list->Items()) {
          const auto* file = edit.StringAt("file");
          const auto* repl = edit.StringAt("replacement");
          const auto* orig_sha = edit.StringAt("original_sha256");
          const auto start = edit.IntegerAt("start_byte");
          const auto end = edit.IntegerAt("end_byte");
          if (!file || !repl || !start || !end || *start < 0 || *end < *start) {
            return std::unexpected(Project::Error(
                "PKG0011", "malformed diagnostic edit payload for " + code));
          }
          const auto resolved = ResolveFixTargetPath(
              root, norm_root_raw, norm_root, excluded_roots, *file);
          if (!resolved) {
            return std::unexpected(resolved.error());
          }
          if (!*resolved) {
            skipped_external = true;
            continue;
          }
          touched_workspace = true;
          pending_group.push_back(
              {(*resolved)->first,
               (*resolved)->second,
               {static_cast<std::size_t>(*start),
                static_cast<std::size_t>(*end), primary_line, primary_col,
                *repl, orig_sha ? *orig_sha : std::string(), code, msg, rule,
                diag_mig_id, fix_id, edit_idx++}});
        }
        if (touched_workspace && skipped_external) {
          return std::unexpected(
              Project::Error("PKG0011",
                             "multi-edit fix for " + code +
                                 " spans outside workspace boundary; "
                                 "refusing partial application"));
        }
        if (touched_workspace) {
          for (auto& item : pending_group) {
            out.rel_names[item.path] = std::move(item.rel);
            out.by_file[item.path].push_back(std::move(item.edit));
          }
          ++out.machine_fix_groups;
        }
      }
    }
    const bool should_defer =
        has_review ||
        (!has_any_fix && (!diag_mig_id.empty() || severity == "error"));
    if (should_defer) {
      std::string display_file = primary_file_raw;
      if (!primary_file_raw.empty()) {
        std::error_code ec;
        const auto abs_primary =
            fs::weakly_canonical(fs::path(primary_file_raw), ec);
        if (!ec) {
          const auto rel_primary = abs_primary.lexically_relative(norm_root);
          if (!rel_primary.empty() && *rel_primary.begin() != "..") {
            display_file = rel_primary.generic_string();
          }
        }
      }
      const auto key =
          std::make_tuple(display_file, primary_line, primary_col, code, rule);
      if (seen_deferred.insert(key).second) {
        std::string guide_url = "docs/migration/language.md";
        if (guide && guide->anchor && *guide->anchor) {
          guide_url += std::string("#") + guide->anchor;
        }
        out.deferred.push_back({std::move(display_file), primary_line,
                                primary_col, code, rule, diag_mig_id,
                                std::move(guide_url), msg});
      }
    }
  }
  return out;
}
}  // namespace

std::expected<ProcessOutput, Project::Error> FixRequest::Check(
    const Project::Graph& inputs, const Project::FeatureSets& features,
    const char* diagnostics_version, bool unit_tests) const {
  const auto compiler_res = Agni::TryExecutablePath();
  if (!compiler_res) {
    return std::unexpected(Project::Error("PKG0002", compiler_res.error()));
  }
  const fs::path& compiler = *compiler_res;
  const auto& entry = inputs.m_Packages.at(inputs.m_Entry);
  const auto state_dir = std::string(".agni");
  if (!custom_cache) {
    if (const auto ok = Agni::TryRequireNoLinks(
            root, fs::path(state_dir) / "compiler", "cache directory");
        !ok) {
      return std::unexpected(Project::Error("PKG0002", ok.error()));
    }
  }
  const auto cache_root =
      custom_cache ? custom_cache_root : (root / state_dir / "compiler");
  const auto plan_text =
      Project::TryRenderSourcePlan(inputs, features, profile_chain);
  if (!plan_text) {
    return std::unexpected(plan_text.error());
  }
  auto plan = PlanFile::Create(*plan_text);
  if (!plan) {
    return std::unexpected(plan.error());
  }
  std::optional<PlanFile> module_list;
  std::vector<std::string> cmd{compiler.string(),
                               "check",
                               entry.m_Entry.string(),
                               "--source-plan",
                               plan->Path().string(),
                               "--cache-root",
                               cache_root.string(),
                               "--target",
                               selected.name,
                               "--lint",
                               "--format",
                               "json",
                               "--diagnostics-version",
                               diagnostics_version};
  if (unit_tests) {
    cmd.push_back("--test");
    const auto test_modules = TestModuleNames(entry);
    if (!test_modules) {
      return std::unexpected(test_modules.error());
    }
    if (!test_modules->empty()) {
      std::string listed;
      for (const auto& name : *test_modules) {
        listed += name + '\n';
      }
      auto list_file = PlanFile::Create(listed);
      if (!list_file) {
        return std::unexpected(list_file.error());
      }
      module_list.emplace(std::move(*list_file));
      cmd.insert(cmd.end(), {"--test-modules", module_list->Path().string()});
    }
  }
  if (build.release) {
    cmd.push_back("--release");
  }
  if (!cpu.empty()) {
    cmd.push_back("--cpu=" + cpu);
  }
  for (const auto& change : target_features) {
    cmd.push_back("--target-feature=" + change);
  }
  if (!build.error_limit.empty()) {
    cmd.insert(cmd.end(), {"--error-limit", build.error_limit});
  }
  if (!build.borrow_scale.empty()) {
    cmd.insert(cmd.end(), {"--borrow-work-scale", build.borrow_scale});
  }
  if (!priority_flag.empty()) {
    cmd.push_back("--priority=" + priority_flag);
  }
  auto res = Agni::TryCaptureProcess(cmd, SIZE_MAX, false, 0, nullptr, nullptr,
                                     &diag_environment);
  if (!res) {
    return std::unexpected(Project::Error("PKG0002", res.error()));
  }
  return std::move(*res);
}

std::expected<int, Project::Error> FixRequest::RunMigration(
    const ProjectFixOptions& options, ProjectReport& report) const {
  const auto& migrate_target = options.migrate_target;
  const bool dry_run = !options.apply_flag;
  const auto& diagnostics_json_path = options.diagnostics_json_path;
  if (migrate_target.empty() ||
      !Agni::DiagnosticRules::is_valid_migration_target(migrate_target)) {
    return std::unexpected(Project::Error(
        "PKG0001", "unknown migration id '" + migrate_target +
                       "'; valid ids: " +
                       Agni::DiagnosticRules::valid_migration_targets_list()));
  }
  Agni::Protocol::Json parsed;
  std::error_code ec;
  if (!diagnostics_json_path.empty()) {
    const auto abs_diag_res = fs::absolute(diagnostics_json_path, ec);
    if (ec) {
      return std::unexpected(
          Project::Error("PKG0002", "cannot resolve diagnostics json path"));
    }
    const auto abs_diag = abs_diag_res.lexically_normal();
    const auto read = Agni::ReadBounded(abs_diag, Agni::SourceSizeLimit());
    if (read.m_Status != Agni::BoundedRead::Status::Ok) {
      return std::unexpected(Project::Error(
          "PKG0002", "cannot read diagnostics json: " + abs_diag.string()));
    }
    auto outcome = Agni::Protocol::TryParseJson(read.m_Text);
    if (!outcome.m_Value) {
      return std::unexpected(Project::Error("PKG0002", outcome.m_Error));
    }
    parsed = std::move(*outcome.m_Value);
  } else {
    auto checked = Check(graph, feature_sets, "1.2");
    if (!checked) {
      return std::unexpected(checked.error());
    }
    report.compiler = std::move(*checked);
    auto outcome = Agni::Protocol::TryParseJson(report.compiler->m_Out);
    if (!outcome.m_Value) {
      return std::unexpected(Project::Error("PKG0002", outcome.m_Error));
    }
    parsed = std::move(*outcome.m_Value);
  }
  const auto* diagnostics = parsed.Get("diagnostics");
  if (!diagnostics || !diagnostics->IsArray()) {
    if (!report.json) {
      report.compiler.reset();
    }
    report.Emit(1, "PKG0002", "invalid compiler diagnostics JSON output");
    return 1;
  }

  const auto norm_root = fs::weakly_canonical(root, ec);
  if (ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot resolve project root"));
  }
  const auto norm_root_raw_res = fs::absolute(root, ec);
  if (ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot resolve project root"));
  }
  const auto norm_root_raw = norm_root_raw_res.lexically_normal();
  const auto excluded_roots = DependencyRoots(graph, norm_root);
  auto plan_res =
      CollectMigrationDiagnostics(*diagnostics, root, norm_root, norm_root_raw,
                                  excluded_roots, migrate_target);
  if (!plan_res) {
    return std::unexpected(plan_res.error());
  }
  auto plan = std::move(*plan_res);

  struct PlannedFile {
    fs::path file_path;
    std::string rel_path;
    std::string updated;
    std::string diff;
    std::size_t edit_count = 0;
  };
  std::vector<PlannedFile> planned_files;
  std::size_t total_edits = 0;
  std::string combined_diff;

  for (auto& [file_path, edits] : plan.by_file) {
    const auto& rel_str = plan.rel_names[file_path];
    const auto read = Agni::ReadBounded(file_path, Agni::SourceSizeLimit());
    if (read.m_Status != Agni::BoundedRead::Status::Ok) {
      return std::unexpected(Project::Error(
          "PKG0002", "cannot read fix target source: " + rel_str));
    }
    const std::string& text = read.m_Text;
    const std::string file_sha = Agni::sha256_hex(text);

    for (const auto& e : edits) {
      if (e.original_sha256.empty() || e.original_sha256 != file_sha) {
        std::string msg = "stale diagnostic edit for ";
        msg += rel_str;
        msg += ':';
        msg += std::to_string(e.line);
        msg += ':';
        msg += std::to_string(e.column);
        msg += " [";
        msg += EditLabel(e);
        msg += "]: expected sha256 ";
        msg += e.original_sha256.empty() ? std::string_view("<missing>")
                                         : std::string_view(e.original_sha256);
        msg += ", found ";
        msg += file_sha;
        return std::unexpected(Project::Error("PKG0011", msg));
      }
      if (e.end > text.size() || e.start > e.end) {
        return std::unexpected(
            Project::Error("PKG0011", "out-of-range diagnostic edit in " +
                                          rel_str + " [" + EditLabel(e) + "]"));
      }
    }

    std::sort(edits.begin(), edits.end(),
              [](const FixEdit& a, const FixEdit& b) {
                return std::tie(a.start, a.end, a.fix_id, a.edit_index) <
                       std::tie(b.start, b.end, b.fix_id, b.edit_index);
              });
    if (const auto ok = RejectOverlappingFixes(edits, rel_str); !ok) {
      return std::unexpected(ok.error());
    }
    auto expanded = edits;
    ApplyEmptyLineExpansion(text, expanded);
    if (const auto ok = RejectOverlappingFixes(expanded, rel_str); !ok) {
      return std::unexpected(ok.error());
    }
    std::string updated = ApplyEditsInMemory(text, expanded);
    if (updated != text) {
      std::string diff = BuildUnifiedDiff(rel_str, text, updated);
      total_edits += expanded.size();
      combined_diff += diff;
      planned_files.push_back({file_path, rel_str, std::move(updated),
                               std::move(diff), expanded.size()});
    }
  }

  if (!dry_run) {
    for (const auto& pf : planned_files) {
      if (const auto ok =
              Agni::TryReplaceFileContents(pf.file_path, pf.updated);
          !ok) {
        return std::unexpected(Project::Error("PKG0002", ok.error()));
      }
    }
    if (diagnostics_json_path.empty()) {
      if (!planned_files.empty()) {
        auto recheck = Check(graph, feature_sets, "1.2");
        if (!recheck) {
          return std::unexpected(recheck.error());
        }
        const auto recheck_outcome = Agni::Protocol::TryParseJson(recheck->m_Out);
        if (!recheck_outcome.m_Value) {
          return std::unexpected(
              Project::Error("PKG0002", recheck_outcome.m_Error));
        }
        const auto& recheck_parsed = *recheck_outcome.m_Value;
        const auto* recheck_diags = recheck_parsed.Get("diagnostics");
        if (!recheck_diags || !recheck_diags->IsArray()) {
          return std::unexpected(Project::Error(
              "PKG0011",
              "post-apply verification failed: invalid compiler report"));
        }
        const auto second_plan = CollectMigrationDiagnostics(
            *recheck_diags, root, norm_root, norm_root_raw, excluded_roots,
            migrate_target);
        if (!second_plan) {
          return std::unexpected(second_plan.error());
        }
        if (!second_plan->by_file.empty()) {
          return std::unexpected(Project::Error(
              "PKG0011", "post-apply verification failed: " +
                             std::to_string(second_plan->machine_fix_groups) +
                             " mechanical fix(es) remain after apply"));
        }
        plan.deferred = second_plan->deferred;
      }
      report.migration.verified_empty_second_diff = true;
    }
  }

  report.migration.active = true;
  report.migration.migrate_target = migrate_target;
  report.migration.dry_run = dry_run;
  report.migration.files_changed = planned_files.size();
  report.migration.edits_applied = total_edits;
  report.migration.unified_diff = std::move(combined_diff);
  report.migration.deferred = std::move(plan.deferred);

  if (!report.json) {
    report.compiler.reset();
    if (!report.quiet) {
      const auto p = Agni::ansi_palette(report.color);
      if (dry_run) {
        std::cerr << p.cyan_bold << "Dry run (--migrate " << migrate_target
                  << "):" << p.reset << " would apply " << total_edits
                  << " edit(s) in " << planned_files.size() << " file(s)\n";
      } else if (total_edits > 0) {
        std::cerr << p.green_bold << "Migrated (--migrate " << migrate_target
                  << "):" << p.reset << " applied " << total_edits
                  << " edit(s) in " << planned_files.size() << " file(s)\n";
      } else {
        std::cerr << "No mechanical migration fixes needed for "
                  << migrate_target << '\n';
      }
      if (!report.migration.deferred.empty()) {
        std::cerr << p.yellow_bold << "Deferred manual review items ("
                  << report.migration.deferred.size() << "):" << p.reset
                  << '\n';
        for (const auto& item : report.migration.deferred) {
          const std::string tag =
              item.rule.empty() ? item.code : (item.code + "/" + item.rule);
          std::cerr << "  " << item.file << ':' << item.line << ':'
                    << item.column << " [" << tag << "] -> see " << item.guide
                    << '\n';
        }
      }
    }
  }
  report.Emit(0);
  return 0;
}
std::expected<int, Project::Error> FixRequest::RunFix(
    bool dry_run, const std::set<std::string>& code_filters, bool include_tests,
    const std::vector<Project::Graph>& test_graphs,
    const Project::FeatureSets& test_feature_sets,
    ProjectReport& report) const {
  std::error_code ec;
  const auto norm_root = fs::weakly_canonical(root, ec);
  if (ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot resolve project root"));
  }
  const auto norm_root_raw_res = fs::absolute(root, ec);
  if (ec) {
    return std::unexpected(
        Project::Error("PKG0002", "cannot resolve project root"));
  }
  const auto norm_root_raw = norm_root_raw_res.lexically_normal();
  const auto excluded_roots = DependencyRoots(graph, norm_root);
  std::map<fs::path, std::vector<FixEdit>> by_file;
  auto collect_from_check =
      [&](const Agni::ProcessOutput& checked) -> std::expected<bool, Project::Error> {
    report.compiler = checked;
    const auto parsed_outcome = Agni::Protocol::TryParseJson(checked.m_Out);
    if (!parsed_outcome.m_Value) {
      return std::unexpected(
          Project::Error("PKG0002", parsed_outcome.m_Error));
    }
    const auto& parsed = *parsed_outcome.m_Value;
    const auto* status = parsed.StringAt("status");
    const auto* diagnostics = parsed.Get("diagnostics");
    // Strict findings still carry the same machine-applicable edits. Never
    // continue after a compiler, configuration or exception error.
    const bool only_lints =
        status && *status == "error" && diagnostics && diagnostics->IsArray() &&
        !diagnostics->Items().empty() &&
        std::all_of(diagnostics->Items().begin(), diagnostics->Items().end(),
                    [](const auto& d) {
                      const auto* severity = d.StringAt("severity");
                      const auto* code = d.StringAt("code");
                      return severity && code &&
                             (*severity != "error" ||
                              !Agni::lint_rule_name(*code).empty());
                    });
    if (!status || (*status != "success" && !only_lints) || !diagnostics ||
        !diagnostics->IsArray()) {
      if (!report.json && diagnostics && diagnostics->IsArray()) {
        const auto p = Agni::ansi_palette(report.color);
        for (const auto& diag : diagnostics->Items()) {
          const auto* sev = diag.StringAt("severity");
          if (!sev || *sev != "error") {
            continue;
          }
          const auto* code = diag.StringAt("code");
          const auto* msg = diag.StringAt("message");
          const auto* span = diag.Get("primary_span");
          const auto* file = span ? span->StringAt("file") : nullptr;
          const auto line =
              span ? span->IntegerAt("start_line").value_or(0) : 0;
          const auto col =
              span ? span->IntegerAt("start_column").value_or(0) : 0;
          std::cerr << (file ? *file : std::string()) << ':' << line << ':'
                    << col << ": " << p.red_bold << "error "
                    << (code ? *code : std::string()) << p.reset << ": "
                    << (msg ? *msg : std::string()) << '\n';
        }
      }
      if (!report.json) {
        report.compiler.reset();
      }
      report.Emit(1, "PKG0010",
                  "cannot apply fixes while compilation errors exist");
      return false;
    }
    for (const auto& diag : diagnostics->Items()) {
      const auto code =
          diag.StringAt("code") ? *diag.StringAt("code") : std::string();
      if (!code_filters.empty() && !code_filters.contains(code)) {
        continue;
      }
      const auto* fixes = diag.Get("fixes");
      if (!fixes || !fixes->IsArray()) {
        continue;
      }
      const auto msg =
          diag.StringAt("message") ? *diag.StringAt("message") : std::string();
      const auto* primary_span = diag.Get("primary_span");
      const std::size_t primary_line = static_cast<std::size_t>(
          primary_span ? primary_span->IntegerAt("start_line").value_or(0) : 0);
      const std::size_t primary_col = static_cast<std::size_t>(
          primary_span ? primary_span->IntegerAt("start_column").value_or(0)
                       : 0);
      for (const auto& fix : fixes->Items()) {
        const auto* applicability = fix.StringAt("applicability");
        if (!applicability || *applicability != "machine_applicable") {
          continue;
        }
        const auto* edit_list = fix.Get("edits");
        if (!edit_list || !edit_list->IsArray()) {
          continue;
        }
        for (const auto& edit : edit_list->Items()) {
          const auto* file = edit.StringAt("file");
          const auto* repl = edit.StringAt("replacement");
          const auto* orig_sha = edit.StringAt("original_sha256");
          const auto start = edit.IntegerAt("start_byte");
          const auto end = edit.IntegerAt("end_byte");
          if (!file || !repl || !start || !end || *start < 0 || *end < *start) {
            continue;
          }
          const auto resolved = ResolveFixTargetPath(
              root, norm_root_raw, norm_root, excluded_roots, *file);
          if (!resolved) {
            return std::unexpected(resolved.error());
          }
          if (!*resolved) {
            continue;
          }
          by_file[(*resolved)->first].push_back(
              {static_cast<std::size_t>(*start),
               static_cast<std::size_t>(*end),
               primary_line,
               primary_col,
               *repl,
               orig_sha ? *orig_sha : std::string(),
               code,
               msg,
               {},
               {},
               0,
               0});
        }
      }
    }
    return true;
  };

  const auto checked = Check(graph, feature_sets, "1.1", include_tests);
  if (!checked) {
    return std::unexpected(checked.error());
  }
  const auto collected = collect_from_check(*checked);
  if (!collected) {
    return std::unexpected(collected.error());
  }
  if (!*collected) {
    return 1;
  }
  if (include_tests) {
    for (const auto& test_graph : test_graphs) {
      const auto test_checked = Check(test_graph, test_feature_sets, "1.1");
      if (!test_checked) {
        return std::unexpected(test_checked.error());
      }
      const auto test_collected = collect_from_check(*test_checked);
      if (!test_collected) {
        return std::unexpected(test_collected.error());
      }
      if (!*test_collected) {
        return 1;
      }
    }
  }

  // Validate the complete edit set before replacing even the first source.
  std::map<fs::path, std::string> replacements;
  std::size_t total_fixes = 0;
  std::size_t modified_files = 0;
  const auto p = Agni::ansi_palette(report.color);
  for (auto& [file_path, edits] : by_file) {
    const auto rel_str =
        file_path.lexically_relative(norm_root).generic_string();
    const auto read = Agni::ReadBounded(file_path, Agni::SourceSizeLimit());
    if (read.m_Status != Agni::BoundedRead::Status::Ok) {
      return std::unexpected(Project::Error(
          "PKG0002", "cannot read fix target source: " + rel_str));
    }
    const std::string& text = read.m_Text;
    const std::string file_sha = Agni::sha256_hex(text);
    std::sort(edits.begin(), edits.end(),
              [](const FixEdit& a, const FixEdit& b) {
                return std::tie(a.start, a.end, a.replacement, a.code) <
                       std::tie(b.start, b.end, b.replacement, b.code);
              });
    edits.erase(std::unique(edits.begin(), edits.end(),
                            [](const FixEdit& a, const FixEdit& b) {
                              return a.start == b.start && a.end == b.end &&
                                     a.replacement == b.replacement &&
                                     a.code == b.code &&
                                     a.original_sha256 == b.original_sha256;
                            }),
                edits.end());
    for (const auto& edit : edits) {
      if ((!edit.original_sha256.empty() && edit.original_sha256 != file_sha) ||
          edit.end > text.size() || edit.start > edit.end) {
        return std::unexpected(Project::Error(
            "PKG0011", "stale or out-of-bounds edit in " + rel_str + ": " +
                           EditLabel(edit)));
      }
    }
    if (const auto ok = RejectOverlappingFixes(edits, rel_str); !ok) {
      return std::unexpected(ok.error());
    }
    ApplyEmptyLineExpansion(text, edits);
    if (const auto ok = RejectOverlappingFixes(edits, rel_str); !ok) {
      return std::unexpected(ok.error());
    }
    std::string updated = ApplyEditsInMemory(text, edits);
    if (updated != text) {
      total_fixes += edits.size();
      ++modified_files;
      if (dry_run) {
        if (!report.json && !report.quiet) {
          for (const auto& e : edits) {
            std::cerr << p.cyan_bold << "would fix" << p.reset << ' ' << rel_str
                      << ':' << e.line << ':' << e.column << ": [" << e.code
                      << "] " << e.message << '\n';
          }
        }
      } else {
        replacements.emplace(file_path, std::move(updated));
      }
    }
  }

  for (const auto& [file_path, updated] : replacements) {
    if (const auto ok = Agni::TryReplaceFileContents(file_path, updated); !ok) {
      return std::unexpected(Project::Error("PKG0002", ok.error()));
    }
  }
  if (!report.json) {
    report.compiler.reset();
    if (!report.quiet) {
      if (dry_run) {
        std::cerr << p.cyan_bold << "Dry run:" << p.reset << " would apply "
                  << total_fixes << " fix(es) in " << modified_files
                  << " file(s)\n";
      } else if (total_fixes > 0) {
        std::cerr << p.green_bold << "Fixed" << p.reset << ' ' << total_fixes
                  << " issue(s) in " << modified_files << " file(s)\n";
      } else {
        std::cerr << "No fixable issues found\n";
      }
    }
  }
  report.Emit(0);
  return 0;
}

}  // namespace Agni::cli
