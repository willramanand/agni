#include "cache/summary.h"

#include <iostream>
#include <memory>

#include "model/Arena.hpp"
#include "model/BodyEffects.hpp"
#include "model/BodySummaries.hpp"
#include "model/BodySummary.hpp"
#include "model/Function.hpp"
#include "model/Program.hpp"
#include "model/SummaryStale.hpp"
#include "model/Unit.hpp"
#include "source/BodySkips.hpp"
#include "source/SourceFile.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"

namespace {
bool CheckEffectCommit() {
  Agni::BodySummaries summaries;
  summaries.recorded.resize(1);
  summaries.recorded_keys.resize(1);
  const Agni::RecordedEffect first{
      Agni::SummaryEffect::kGenericCall, "fn", "", {"ab", "c"}};
  const Agni::RecordedEffect other{
      Agni::SummaryEffect::kGenericCall, "fn", "", {"a", "bc"}};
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
  invalid.kind = Agni::SummaryEffect::kDiagnostic;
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
  Agni::UnitSummary saved;
  Agni::BodySummaries summaries;
  Agni::Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<Agni::Unit>());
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
  Agni::ApplySummaryBits(program);
  if (!function.replaces_parameters.empty() ||
      function.replacement_calls.empty()) {
    return false;
  }
  summaries.used[0] = &saved;
  Agni::ApplySummaryBits(program);
  if (function.replaces_parameters != record.replaces ||
      function.replacement_spans.size() != 2 ||
      !function.replacement_calls.empty() ||
      function.inferred_receiver_view.active) {
    return false;
  }
  record.replaces.clear();
  view.link_name = function.link_name;
  Agni::ApplySummaryBits(program);
  return function.inferred_receiver_view.active &&
         function.replaces_parameters.size() == 2 &&
         !function.replaces_parameters[0] && !function.replaces_parameters[1];
}

bool CheckSourceReuse() {
  Agni::Source source{"m.agni", "abcdefg", {}};
  Agni::BodySummaries summaries;
  summaries.context = "project";
  summaries.std_context = "shared";
  auto& local = summaries.loaded.units.emplace_back();
  local.source =
      Agni::SummarySourceKey(summaries.secret, summaries.context, source);
  local.functions.resize(3);
  local.functions[0].body_start = 5;
  local.functions[0].body_end = 7;
  local.functions[2].body_start = 1;
  local.functions[2].body_end = 4;
  auto& shared = summaries.std_loaded.units.emplace_back();
  shared.source =
      Agni::SummarySourceKey(summaries.secret, summaries.std_context, source);
  shared.functions.resize(1);
  shared.functions[0].body_start = 2;
  shared.functions[0].body_end = 3;
  summaries.Index();
  const Agni::BodySkips& loader = summaries;
  const auto spans = loader.SkippedBodies(source);
  if (spans.size() != 2 || spans[0].m_Start != 1 || spans[0].m_End != 4 ||
      spans[1].m_Start != 5 || spans[1].m_End != 7)
    return false;
  summaries.loaded.units.clear();
  summaries.Index();
  const auto fallback = loader.SkippedBodies(source);
  if (fallback.size() != 1 || fallback.front().m_Start != 2 ||
      fallback.front().m_End != 3)
    return false;
  loader.ForgetSource(source);
  if (!summaries.source_keys.empty() || !summaries.std_source_keys.empty())
    return false;
  source.m_Text[0] = 'A';
  return loader.SkippedBodies(source).empty();
}

bool CheckLazyBodies() {
  Agni::Source source{
      "unit.agni",
      "module demo; pub fn calc(x: i32): i32 { return x + 2 * 3; }",
      {}};
  Agni::Program program;
  auto& unit = *program.units.emplace_back(std::make_unique<Agni::Unit>());
  unit.source = &source;
  unit.module = Agni::ParseDeclOnly(source, Agni::Lex(source));
  auto& fn = unit.module.functions.at(0);
  Agni::BodySummaries summaries;
  const auto* outer = Agni::current_ast_arena;
  fn.summary_skipped = true;
  if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  if (!fn.lazy_body.m_End || summaries.lazy_parsed != 0 ||
      Agni::current_ast_arena != outer)
    return false;
  fn.summary_skipped = false;
  source.m_Text[47] = ')';
  if (summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  if (!fn.lazy_body.m_End || summaries.lazy_parsed ||
      !source.m_Diagnostics.empty() || !source.m_Warnings.empty() ||
      Agni::current_ast_arena != outer)
    return false;
  source.m_Text[47] = 'x';
  if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  return !fn.lazy_body.m_End && summaries.lazy_parsed == 1 &&
         Agni::current_ast_arena == outer;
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
