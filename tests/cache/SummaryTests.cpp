#include "cache/Summary.hpp"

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
  summaries.m_Recorded.resize(1);
  summaries.m_RecordedKeys.resize(1);
  const Agni::RecordedEffect first{
      Agni::SummaryEffect::GenericCall, "fn", "", {"ab", "c"}};
  const Agni::RecordedEffect other{
      Agni::SummaryEffect::GenericCall, "fn", "", {"a", "bc"}};
  summaries.m_PendingEffects = {first, first, other};
  if (!summaries.CommitPendingEffects(0) ||
      !summaries.m_PendingEffects.empty() || summaries.m_Recorded[0].size() != 2 ||
      summaries.m_Recorded[0][0] != first || summaries.m_Recorded[0][1] != other) {
    return false;
  }
  summaries.m_PendingEffects.push_back(first);
  if (!summaries.CommitPendingEffects(0) || summaries.m_Recorded[0].size() != 2) {
    return false;
  }
  auto invalid = first;
  invalid.m_Kind = Agni::SummaryEffect::Diagnostic;
  summaries.m_PendingEffects.push_back(invalid);
  if (summaries.CommitPendingEffects(0) || !summaries.m_PendingEffects.empty() ||
      summaries.m_Recorded[0].size() != 2) {
    return false;
  }
  summaries.m_PendingEffects.push_back(first);
  return !summaries.CommitPendingEffects(1) &&
         summaries.m_PendingEffects.empty();
}

bool CheckBorrowReplay() {
  Agni::UnitSummary saved;
  Agni::BodySummaries summaries;
  Agni::Program program;
  auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
  auto& function = unit.m_Module.m_Functions.emplace_back();
  function.m_LinkName = "f";
  function.m_Parameters.resize(2);
  function.m_ReplacementCalls.emplace_back();
  auto& record = saved.m_Functions.emplace_back();
  record.m_Replaces = {false, true};
  auto& view = saved.m_InferredViews.emplace_back();
  view.m_LinkName = "wrong";
  view.m_View.m_Active = true;
  program.m_BodySummaries = &summaries;
  summaries.m_Used = {nullptr};
  Agni::ApplySummaryBits(program);
  if (!function.m_ReplacesParameters.empty() ||
      function.m_ReplacementCalls.empty()) {
    return false;
  }
  summaries.m_Used[0] = &saved;
  Agni::ApplySummaryBits(program);
  if (function.m_ReplacesParameters != record.m_Replaces ||
      function.m_ReplacementSpans.size() != 2 ||
      !function.m_ReplacementCalls.empty() ||
      function.m_InferredReceiverView.m_Active) {
    return false;
  }
  record.m_Replaces.clear();
  view.m_LinkName = function.m_LinkName;
  Agni::ApplySummaryBits(program);
  return function.m_InferredReceiverView.m_Active &&
         function.m_ReplacesParameters.size() == 2 &&
         !function.m_ReplacesParameters[0] && !function.m_ReplacesParameters[1];
}

bool CheckSourceReuse() {
  Agni::Source source{"m.agni", "abcdefg", {}};
  Agni::BodySummaries summaries;
  summaries.m_Context = "project";
  summaries.m_StdContext = "shared";
  auto& local = summaries.m_Loaded.m_Units.emplace_back();
  local.m_Source =
      Agni::SummarySourceKey(summaries.m_Secret, summaries.m_Context, source);
  local.m_Functions.resize(3);
  local.m_Functions[0].m_BodyStart = 5;
  local.m_Functions[0].m_BodyEnd = 7;
  local.m_Functions[2].m_BodyStart = 1;
  local.m_Functions[2].m_BodyEnd = 4;
  auto& shared = summaries.m_StdLoaded.m_Units.emplace_back();
  shared.m_Source =
      Agni::SummarySourceKey(summaries.m_Secret, summaries.m_StdContext, source);
  shared.m_Functions.resize(1);
  shared.m_Functions[0].m_BodyStart = 2;
  shared.m_Functions[0].m_BodyEnd = 3;
  summaries.Index();
  const Agni::BodySkips& loader = summaries;
  const auto spans = loader.SkippedBodies(source);
  if (spans.size() != 2 || spans[0].m_Start != 1 || spans[0].m_End != 4 ||
      spans[1].m_Start != 5 || spans[1].m_End != 7)
    return false;
  summaries.m_Loaded.m_Units.clear();
  summaries.Index();
  const auto fallback = loader.SkippedBodies(source);
  if (fallback.size() != 1 || fallback.front().m_Start != 2 ||
      fallback.front().m_End != 3)
    return false;
  loader.ForgetSource(source);
  if (!summaries.m_SourceKeys.empty() || !summaries.m_StdSourceKeys.empty())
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
  auto& unit = *program.m_Units.emplace_back(std::make_unique<Agni::Unit>());
  unit.m_Source = &source;
  unit.m_Module = Agni::ParseDeclOnly(source, Agni::Lex(source));
  auto& fn = unit.m_Module.m_Functions.at(0);
  Agni::BodySummaries summaries;
  const auto* outer = Agni::g_CurrentAstArena;
  fn.m_SummarySkipped = true;
  if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  if (!fn.m_LazyBody.m_End || summaries.m_LazyParsed != 0 ||
      Agni::g_CurrentAstArena != outer)
    return false;
  fn.m_SummarySkipped = false;
  source.m_Text[47] = ')';
  if (summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  if (!fn.m_LazyBody.m_End || summaries.m_LazyParsed ||
      !source.m_Diagnostics.empty() || !source.m_Warnings.empty() ||
      Agni::g_CurrentAstArena != outer)
    return false;
  source.m_Text[47] = 'x';
  if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  if (!summaries.EnterUnit(program, 0, Agni::ParseLazyBody)) return false;
  return !fn.m_LazyBody.m_End && summaries.m_LazyParsed == 1 &&
         Agni::g_CurrentAstArena == outer;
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
