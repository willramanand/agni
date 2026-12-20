#include "syntax/parser.h"

#include <cstddef>
#include <stdexcept>
#include <string>
#include <vector>

#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/span.h"
#include "stack.hpp"
#include "std_snapshot.hpp"
#include "syntax/layout.h"
#include "syntax/lexer.h"
#include "syntax/token.h"
#include "syntax/trivia.h"

namespace {

void Require(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

bool At(crux::Span span, std::size_t start, std::size_t end) {
  return span.start == start && span.end == end;
}

void CheckInterpolation() {
  crux::Source source{"format.agni", "// note\n$\"a {x + 2:04} b\"", {}};
  std::vector<crux::Trivia> trivia;
  const auto tokens = crux::lex(source, &trivia);
  Require(trivia.size() == 2 && trivia[0].kind == crux::Trivia::LineComment &&
              At(trivia[0].span, 0, 7) &&
              trivia[1].kind == crux::Trivia::Whitespace &&
              At(trivia[1].span, 7, 8),
          "comment and newline spans");
  Require(tokens.size() == 2 && tokens.front().kind == crux::Token::Text &&
              tokens.front().text == source.text.substr(8) &&
              At(tokens.front().span, 8, 25) &&
              tokens.back().kind == crux::Token::End &&
              At(tokens.back().span, 25, 25),
          "interpolation token and EOF spans");
  const auto holes = crux::interpolation_holes(source, 8);
  Require(holes.size() == 1 && holes[0].open == 12 && holes[0].split == 18 &&
              holes[0].close == 21,
          "interpolation format boundary");
  const auto inner = crux::lex_interpolation_hole(source, 13, 18);
  Require(inner.size() == 4 && inner[0].text == "x" && inner[1].text == "+" &&
              inner[2].text == "2" && At(inner[1].span, 15, 16) &&
              At(inner.back().span, 18, 18),
          "interpolation absolute offsets");
}

void CheckFunction(const crux::Function& fn) {
  Require(fn.name == "calc" && At(fn.span, 13, 59) &&
              fn.parameters.size() == 1 && fn.parameters[0].name == "x" &&
              fn.parameters[0].type.name == "i32" && fn.result.name == "i32",
          "declaration and signature");
  Require(fn.body && At(fn.body->span, 38, 59) &&
              fn.body->statements.size() == 1 &&
              fn.body->statements[0]->kind == crux::Stmt::Return,
          "function body");
  const auto& expr = fn.body->statements[0]->expr;
  Require(expr && expr->kind == crux::Expr::Binary && expr->text == "+" &&
              At(expr->span, 47, 56) && expr->args.size() == 2 &&
              expr->args[0]->text == "x" &&
              expr->args[1]->kind == crux::Expr::Binary &&
              expr->args[1]->text == "*" && expr->args[1]->args.size() == 2 &&
              expr->args[1]->args[0]->text == "2" &&
              expr->args[1]->args[1]->text == "3",
          "arithmetic precedence and expression span");
}

void CheckLazyBodies() {
  crux::Source source{
      "unit.agni",
      "module demo; pub fn calc(x: i32): i32 { return x + 2 * 3; }",
      {}};
  const auto tokens = crux::lex(source);
  const auto full = crux::parse(source, tokens);
  Require(full.name == "demo" && full.functions.size() == 1 &&
              full.functions.front().body_portable,
          "portable free function");
  CheckFunction(full.functions.front());
  auto declaration = crux::parse_decl_only(source, tokens);
  auto& fn = declaration.functions.at(0);
  Require(At(fn.lazy_body, 38, 59) && fn.body && fn.body->statements.empty(),
          "skipped declaration body");
  const auto skipped = crux::lex_skipping(source, {fn.lazy_body});
  Require(skipped && skipped->size() >= 2 &&
              (*skipped)[skipped->size() - 2].text == crux::lazy_body_text &&
              !crux::lex_skipping(source, {{38, 60}}),
          "lazy lexer range and invalid end");
  auto replay = crux::parse(source, *skipped);
  auto& pending = replay.functions.at(0);
  const auto* original = pending.body.get();
  source.text[47] = ')';
  {
    crux::AstArenaScope scope(replay.arena.get());
    Require(!crux::parse_lazy_body(source, pending) &&
                pending.body.get() == original &&
                At(pending.lazy_body, 38, 59) && source.diagnostics.empty() &&
                source.warnings.empty(),
            "failed lazy parse rolls back");
    source.text[47] = 'x';
    Require(
        crux::parse_lazy_body(source, pending) && At(pending.lazy_body, 0, 0),
        "lazy body materialization");
  }
  CheckFunction(pending);
}

void CheckEntry() {
  crux::Source source{"entry.agni", "module demo; async fn main() {}", {}};
  const auto tokens = crux::lex(source);
  const auto module = crux::parse(source, tokens);
  Require(module.functions.size() == 2 &&
              module.functions[0].name == "$main_op" &&
              module.functions[1].name == "main" && module.functions[1].body &&
              At(module.functions[1].body->span, 13, 31) &&
              module.imports.size() == 1 && module.imports[0].alias == "$task",
          "async entry synthesis");
  crux::SyntaxLayout layout;
  const auto written = crux::parse(source, tokens, &layout);
  Require(source.diagnostics.empty() && written.functions.size() == 1 &&
              written.functions.front().name == "main" &&
              written.imports.empty() && layout.tokens.size() == 10,
          "formatter sees only written entry");
}

void CheckRecovery() {
  crux::Source source{"recover.agni",
                      "module demo; fn broken() { let x = ; } fn also() { let "
                      "y = ; } fn next() {}",
                      {}};
  const auto module = crux::parse(source, crux::lex(source));
  Require(module.functions.size() == 3 &&
              module.functions.back().name == "next" &&
              At(module.functions.back().span, 63, 75) &&
              source.diagnostics.size() == 2,
          "resume after malformed statements");
  for (std::size_t i = 0; i < 2; ++i) {
    const auto& error = source.diagnostics[i];
    Require(error.code == "E0003" && error.message == "expected expression" &&
                At(error.span, 35 + i * 24, 36 + i * 24),
            "recovered error code, message and span");
  }
  crux::Source unterminated{
      "text.agni", "module demo; fn bad() { let x = \"unfinished; }", {}};
  try {
    crux::lex(unterminated);
    throw std::runtime_error("accepted unterminated string");
  } catch (const crux::Stop&) {
    const auto& error = unterminated.diagnostics.at(0);
    Require(error.code == "E0007" && At(error.span, 32, 46) &&
                error.message == "unterminated text literal",
            "lexer error code, message and span");
  }
}

void CheckNesting() {
  const auto limit = crux::depth_limits().nesting;
  crux::Source source{
      "depth.agni",
      "module demo; fn f() { let x = " + std::string(limit + 5, '(') + "1" +
          std::string(limit + 5, ')') + "; }",
      {}};
  try {
    crux::parse(source, crux::lex(source));
    throw std::runtime_error("accepted excessive nesting");
  } catch (const crux::Stop&) {
    const auto& error = source.diagnostics.at(0);
    Require(error.code == "E0002" && At(error.span, limit + 28, limit + 29) &&
                error.message ==
                    "nesting exceeds the compiler's stack-derived limit of " +
                        std::to_string(limit) + " levels",
            "stack-derived rejection boundary");
  }
}
}  // namespace

void CheckParserContracts() {
  CheckInterpolation();
  CheckLazyBodies();
  CheckEntry();
  CheckRecovery();
  CheckNesting();
}
