#include "syntax/parser.h"

#include <cstddef>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/module.h"
#include "platform/environment.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/entry.h"
#include "syntax/layout.h"
#include "syntax/lexer_internal.h"
#include "syntax/parser_internal.h"
#include "syntax/token.h"

namespace crux {

using syntax_internal::LexRange;
using syntax_internal::Parser;

// Test hook (c1 review): AGNI_INTERNAL_TYPE_SCAN=1 prints the tokens the
// type-argument scans visited, so a test can show the scan stays linear in the
// source (C++ parser only).
static bool TypeScanReport() {
  static const bool kReport =
      EnvironmentValue("AGNI_INTERNAL_TYPE_SCAN").value_or("") == "1";
  return kReport;
}
namespace {
Module ParseImpl(Source& source, const std::vector<Token>& tokens,
                  SyntaxLayout* layout, bool decl_only_bodies) {
  auto arena = std::make_shared<AstArena>();
  Module result;
  {
    AstArenaScope scope(arena.get());
    Parser parser(source, tokens, layout, decl_only_bodies);
    result = parser.ParseModule();
    result.embeds = parser.TakeEmbeds();
    result.condition_blocks = parser.TakeConditionBlocks();
    syntax_internal::FinishModule(result, tokens, parser.ParsedTextLiterals(),
                                  parser.ParsedCTextLiterals(),
                                  layout != nullptr);
    if (TypeScanReport()) {
      std::cerr << "type-scan " << parser.TypeScanTokens() << '\n';
      std::cerr << "statement-scan " << parser.StatementScanTokens() << '\n';
    }
  }
  result.arena = std::move(arena);
  return result;
}
}  // namespace
Module Parse(Source& source, const std::vector<Token>& tokens,
             SyntaxLayout* layout) {
  return ParseImpl(source, tokens, layout, false);
}
Module ParseDeclOnly(Source& source, const std::vector<Token>& tokens,
                       SyntaxLayout* layout) {
  return ParseImpl(source, tokens, layout, true);
}
bool ParseLazyBody(Source& source, Function& f) {
  const Span span = f.lazy_body;
  if (span.end <= span.start || span.end > source.text.size()) {
    return false;
  }
  const size_t diagnostics = source.diagnostics.size(),
               warnings = source.warnings.size();
  S body;
  try {
    const auto tokens = LexRange(source, span.start, span.end, nullptr);
    if (tokens.back().span.start == span.end) {
      Parser parser(source, tokens, nullptr);
      body = parser.ParseLazyBody(f);
    }
  } catch (const Stop&) {
    body = nullptr;
  }
  if (!body || source.diagnostics.size() != diagnostics ||
      source.warnings.size() != warnings || body->span.start != span.start ||
      body->span.end != span.end) {
    source.diagnostics.resize(diagnostics);
    source.warnings.resize(warnings);
    return false;
  }
  f.body = std::move(body);
  f.lazy_body = {};
  return true;
}

}  // namespace crux
