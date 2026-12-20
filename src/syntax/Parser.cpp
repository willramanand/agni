#include "syntax/Parser.hpp"

#include <cstddef>
#include <memory>
#include <ostream>
#include <string>
#include <utility>
#include <vector>

#include "diagnostics/Recovery.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "source/Span.hpp"
#include "syntax/Entry.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace Agni {

using syntax_internal::Parser;
using syntax_internal::TryLexRange;

namespace {
bool TryParseImpl(Source& source, const std::vector<Token>& tokens,
                  ParseOptions options, bool decl_only_bodies, Module& out) {
  if (tokens.empty() || tokens.back().kind != Token::kEnd) {
    return false;
  }
  auto arena = std::make_shared<AstArena>();
  Module result;
  {
    AstArenaScope scope(arena.get());
    Parser parser(source, tokens, options.layout, decl_only_bodies);
    result = parser.ParseModule();
    if (parser.Stopped()) {
      return false;
    }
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
  out = std::move(result);
  return true;
}
}  // namespace
bool TryParse(Source& source, const std::vector<Token>& tokens, Module& out,
              ParseOptions options) {
  return TryParseImpl(source, tokens, options, false, out);
}
Module Parse(Source& source, const std::vector<Token>& tokens,
             ParseOptions options) {
  Module out;
  if (!TryParse(source, tokens, out, options)) {
    SetThreadBail(ThreadBailKind::Stop);
  }
  return out;
}
bool TryValidateLexParse(Source& source, std::vector<Trivia>* trivia,
                         ParseOptions options, Module& out) noexcept {
  if (!source.TryValidate()) {
    return false;
  }
  std::vector<Token> tokens;
  if (!TryLex(source, tokens, trivia)) {
    return false;
  }
  return TryParse(source, tokens, out, options);
}
bool TryParseDeclOnly(Source& source, const std::vector<Token>& tokens,
                      Module& out, ParseOptions options) {
  return TryParseImpl(source, tokens, options, true, out);
}
Module ParseDeclOnly(Source& source, const std::vector<Token>& tokens,
                     ParseOptions options) {
  Module out;
  if (!TryParseDeclOnly(source, tokens, out, options)) {
    SetThreadBail(ThreadBailKind::Stop);
  }
  return out;
}
bool ParseLazyBody(Source& source, Function& f) {
  const Span span = f.lazy_body;
  if (span.m_End <= span.m_Start || span.m_End > source.m_Text.size()) {
    return false;
  }
  const size_t diagnostics = source.m_Diagnostics.size(),
               warnings = source.m_Warnings.size();
  S body;
  std::vector<Token> tokens;
  if (TryLexRange(source, span.m_Start, span.m_End, nullptr, tokens) &&
      tokens.back().span.m_Start == span.m_End) {
    Parser parser(source, tokens, nullptr);
    body = parser.ParseLazyBody(f);
    if (parser.Stopped()) {
      body = nullptr;
    }
  }
  if (!body || source.m_Diagnostics.size() != diagnostics ||
      source.m_Warnings.size() != warnings || body->span.m_Start != span.m_Start ||
      body->span.m_End != span.m_End) {
    source.m_Diagnostics.resize(diagnostics);
    source.m_Warnings.resize(warnings);
    return false;
  }
  f.body = std::move(body);
  f.lazy_body = {};
  return true;
}

}  // namespace Agni
