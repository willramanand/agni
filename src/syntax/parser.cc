#include "syntax/parser.h"

#include <cstddef>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/module.h"
#include "source/source_file.h"
#include "source/span.h"
#include "syntax/entry.h"
#include "syntax/lexer.h"
#include "syntax/lexer_internal.h"
#include "syntax/parser_internal.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace crux {

using syntax_internal::Parser;
using syntax_internal::TryLexRange;

namespace {
Module ParseImpl(Source& source, const std::vector<Token>& tokens,
                 ParseOptions options, bool decl_only_bodies) {
  auto arena = std::make_shared<AstArena>();
  Module result;
  {
    AstArenaScope scope(arena.get());
    Parser parser(source, tokens, options.layout, decl_only_bodies);
    result = parser.ParseModule();
    result.embeds = parser.TakeEmbeds();
    result.condition_blocks = parser.TakeConditionBlocks();
    syntax_internal::FinishModule(result, tokens, parser.ParsedTextLiterals(),
                                  parser.ParsedCTextLiterals(),
                                  options.layout != nullptr);
    if (options.scan_report) {
      *options.scan_report << "type-scan " << parser.TypeScanTokens() << '\n';
      *options.scan_report << "statement-scan " << parser.StatementScanTokens()
                           << '\n';
    }
  }
  result.arena = std::move(arena);
  return result;
}
}  // namespace
Module Parse(Source& source, const std::vector<Token>& tokens,
             ParseOptions options) {
  return ParseImpl(source, tokens, options, false);
}
bool TryValidateLexParse(Source& source, std::vector<Trivia>* trivia,
                         ParseOptions options, Module& out) noexcept {
  try {
    source.validate();
    auto tokens = Lex(source, trivia);
    out = Parse(source, tokens, options);
    return true;
  } catch (const Stop&) {
    return false;
  }
}
Module ParseDeclOnly(Source& source, const std::vector<Token>& tokens,
                     ParseOptions options) {
  return ParseImpl(source, tokens, options, true);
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
    std::vector<Token> tokens;
    if (TryLexRange(source, span.start, span.end, nullptr, tokens) &&
        tokens.back().span.start == span.end) {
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
