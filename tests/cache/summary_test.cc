#include "cache/summary.h"

#include <iostream>
#include <memory>

#include "model/arena.h"
#include "model/body_summaries.h"
#include "model/program.h"
#include "model/summary_stale.h"
#include "model/unit.h"
#include "source/body_skips.h"
#include "source/source_file.h"
#include "syntax/lexer.h"
#include "syntax/parser.h"

namespace {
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
  if (CheckSourceReuse() && CheckLazyBodies()) return 0;
  std::cerr << "summary span selection or deferred parsing changed\n";
  return 1;
}
