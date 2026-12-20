#include "cache/summary.h"

#include <iostream>
#include <memory>

#include "model/arena.h"
#include "model/body_effects.h"
#include "model/body_summaries.h"
#include "model/body_summary.h"
#include "model/function.h"
#include "model/program.h"
#include "model/summary_stale.h"
#include "model/unit.h"
#include "source/body_skips.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace {
bool CheckEffectCommit() {
  crux::BodySummaries summaries;
  summaries.recorded.resize(1);
  summaries.recorded_keys.resize(1);
  const crux::RecordedEffect first{
      crux::SummaryEffect::kGenericCall, "fn", "", {"ab", "c"}};
  const crux::RecordedEffect other{
      crux::SummaryEffect::kGenericCall, "fn", "", {"a", "bc"}};
  summaries.pending_effects = {first, first, other};
  if (!summaries.CommitPendingEffects(0) ||
      !summaries.pending_effects.empty() || summaries.recorded[0].size() != 2 ||
      summaries.recorded[0][0] != first || summaries.recorded[0][1] != other) {
    return false;
  }
  summaries.pending_effects.push_back(first);
  if (!summaries.CommitPendingEffects(0) || summaries.recorded[0].size() != 2) {
    return false;
  }
  auto invalid = first;
  invalid.kind = crux::SummaryEffect::kDiagnostic;
  summaries.pending_effects.push_back(invalid);
  if (summaries.CommitPendingEffects(0) || !summaries.pending_effects.empty() ||
      summaries.recorded[0].size() != 2) {
    return false;
  }
  summaries.pending_effects.push_back(first);
  return !summaries.CommitPendingEffects(1) &&
         summaries.pending_effects.empty();
}

bool CheckBorrowReplay() {
  crux::UnitSummary saved;
  crux::BodySummaries summaries;
  crux::Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<crux::Unit>());
  auto& function = unit.module.functions.emplace_back();
  function.link_name = "f";
  function.parameters.resize(2);
  function.replacement_calls.emplace_back();
  auto& record = saved.functions.emplace_back();
  record.replaces = {false, true};
  auto& view = saved.inferred_views.emplace_back();
  view.link_name = "wrong";
  view.view.active = true;
  program.body_summaries = &summaries;
  summaries.used = {nullptr};
  crux::ApplySummaryBits(program);
  if (!function.replaces_parameters.empty() ||
      function.replacement_calls.empty()) {
    return false;
  }
  summaries.used[0] = &saved;
  crux::ApplySummaryBits(program);
  if (function.replaces_parameters != record.replaces ||
      function.replacement_spans.size() != 2 ||
      !function.replacement_calls.empty() ||
      function.inferred_receiver_view.active) {
    return false;
  }
  record.replaces.clear();
  view.link_name = function.link_name;
  crux::ApplySummaryBits(program);
  return function.inferred_receiver_view.active &&
         function.replaces_parameters.size() == 2 &&
         !function.replaces_parameters[0] && !function.replaces_parameters[1];
}

bool CheckSourceReuse() {
  crux::Source source{"m.agni", "abcdefg", {}};
  crux::BodySummaries summaries;
  summaries.context = "project";
  summaries.std_context = "shared";
  auto& local = summaries.loaded.units.emplace_back();
  local.source =
      crux::SummarySourceKey(summaries.secret, summaries.context, source);
  local.functions.resize(3);
  local.functions[0].body_start = 5;
  local.functions[0].body_end = 7;
  local.functions[2].body_start = 1;
  local.functions[2].body_end = 4;
  auto& shared = summaries.std_loaded.units.emplace_back();
  shared.source =
      crux::SummarySourceKey(summaries.secret, summaries.std_context, source);
  shared.functions.resize(1);
  shared.functions[0].body_start = 2;
  shared.functions[0].body_end = 3;
  summaries.Index();
  const crux::BodySkips& loader = summaries;
  const auto spans = loader.SkippedBodies(source);
  if (spans.size() != 2 || spans[0].start != 1 || spans[0].end != 4 ||
      spans[1].start != 5 || spans[1].end != 7)
    return false;
  summaries.loaded.units.clear();
  summaries.Index();
  const auto fallback = loader.SkippedBodies(source);
  if (fallback.size() != 1 || fallback.front().start != 2 ||
      fallback.front().end != 3)
    return false;
  loader.ForgetSource(source);
  if (!summaries.source_keys.empty() || !summaries.std_source_keys.empty())
    return false;
  source.text[0] = 'A';
  return loader.SkippedBodies(source).empty();
}

bool CheckLazyBodies() {
  crux::Source source{
      "unit.agni",
      "module demo; pub fn calc(x: i32): i32 { return x + 2 * 3; }",
      {}};
  crux::Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<crux::Unit>());
  unit.source = &source;
  unit.module = crux::ParseDeclOnly(source, crux::Lex(source));
  auto& fn = unit.module.functions.at(0);
  crux::BodySummaries summaries;
  const auto* outer = crux::current_ast_arena;
  fn.summary_skipped = true;
  summaries.EnterUnit(program, 0, crux::ParseLazyBody);
  if (!fn.lazy_body.end || summaries.lazy_parsed != 0 ||
      crux::current_ast_arena != outer)
    return false;
  fn.summary_skipped = false;
  source.text[47] = ')';
  try {
    summaries.EnterUnit(program, 0, crux::ParseLazyBody);
    return false;
  } catch (const crux::SummaryStale&) {
    if (!fn.lazy_body.end || summaries.lazy_parsed ||
        !source.diagnostics.empty() || !source.warnings.empty() ||
        crux::current_ast_arena != outer)
      return false;
  }
  source.text[47] = 'x';
  summaries.EnterUnit(program, 0, crux::ParseLazyBody);
  summaries.EnterUnit(program, 0, crux::ParseLazyBody);
  return !fn.lazy_body.end && summaries.lazy_parsed == 1 &&
         crux::current_ast_arena == outer;
}
}  // namespace

int main() {
  if (!CheckEffectCommit()) {
    std::cerr << "summary effect commit changed\n";
    return 1;
  }
  if (!CheckBorrowReplay()) {
    std::cerr << "summary replacement or receiver replay changed\n";
    return 1;
  }
  if (CheckSourceReuse() && CheckLazyBodies()) return 0;
  std::cerr << "summary span selection or deferred parsing changed\n";
  return 1;
}
