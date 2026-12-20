#include "syntax/parser.h"

#include <cstddef>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "base/depth_limits.h"
#include "diagnostics/diagnostic.h"
#include "diagnostics/stop.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/declarations.h"
#include "model/function.h"
#include "model/module.h"
#include "model/type.h"
#include "source/source_file.h"
#include "source/source_limits.h"
#include "source/span.h"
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

void CheckScanReport() {
  crux::Source source{"scan.agni", "module demo; fn main() {}", {}};
  const auto tokens = crux::Lex(source);
  std::ostringstream report;
  crux::Parse(source, tokens, {.scan_report = &report});
  crux::Parse(source, tokens, {.scan_report = nullptr});
  crux::ParseDeclOnly(source, tokens, {.scan_report = &report});
  Require(report.str() ==
              "type-scan 0\nstatement-scan 0\n"
              "type-scan 0\nstatement-scan 0\n",
          "parse scan sink or count changed");
}

void CheckInterpolation() {
  crux::Source source{"format.agni", "// note\n$\"a {x + 2:04} b\"", {}};
  std::vector<crux::Trivia> trivia;
  const auto tokens = crux::Lex(source, &trivia);
  Require(trivia.size() == 2 && trivia[0].kind == crux::Trivia::kLineComment &&
              At(trivia[0].span, 0, 7) &&
              trivia[1].kind == crux::Trivia::kWhitespace &&
              At(trivia[1].span, 7, 8),
          "comment and newline spans");
  Require(tokens.size() == 2 && tokens.front().kind == crux::Token::kText &&
              tokens.front().text == source.text.substr(8) &&
              At(tokens.front().span, 8, 25) &&
              tokens.back().kind == crux::Token::kEnd &&
              At(tokens.back().span, 25, 25),
          "interpolation token and EOF spans");
  const auto holes = crux::InterpolationHoles(source, 8);
  Require(holes.size() == 1 && holes[0].open == 12 && holes[0].split == 18 &&
              holes[0].close == 21,
          "interpolation format boundary");
  const auto inner = crux::LexInterpolationHole(source, 13, 18);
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
  const auto tokens = crux::Lex(source);
  const auto full = crux::Parse(source, tokens);
  Require(full.name == "demo" && full.functions.size() == 1 &&
              full.functions.front().body_portable,
          "portable free function");
  CheckFunction(full.functions.front());
  auto declaration = crux::ParseDeclOnly(source, tokens);
  auto& fn = declaration.functions.at(0);
  Require(At(fn.lazy_body, 38, 59) && fn.body && fn.body->statements.empty(),
          "skipped declaration body");
  const auto skipped = crux::LexSkipping(source, {fn.lazy_body});
  Require(skipped && skipped->size() >= 2 &&
              (*skipped)[skipped->size() - 2].text == crux::kLazyBodyText &&
              !crux::LexSkipping(source, {{38, 60}}),
          "lazy lexer range and invalid end");
  auto replay = crux::Parse(source, *skipped);
  auto& pending = replay.functions.at(0);
  const auto* original = pending.body.get();
  source.text[47] = ')';
  {
    crux::AstArenaScope scope(replay.arena.get());
    Require(!crux::ParseLazyBody(source, pending) &&
                pending.body.get() == original &&
                At(pending.lazy_body, 38, 59) && source.diagnostics.empty() &&
                source.warnings.empty(),
            "failed lazy parse rolls back");
    source.text[47] = 'x';
    Require(crux::ParseLazyBody(source, pending) && At(pending.lazy_body, 0, 0),
            "lazy body materialization");
  }
  CheckFunction(pending);
}

void CheckEntry() {
  crux::Source source{"entry.agni", "module demo; async fn main() {}", {}};
  const auto tokens = crux::Lex(source);
  const auto module = crux::Parse(source, tokens);
  Require(module.functions.size() == 2 &&
              module.functions[0].name == "$main_op" &&
              module.functions[1].name == "main" && module.functions[1].body &&
              At(module.functions[1].body->span, 13, 31) &&
              module.imports.size() == 1 && module.imports[0].alias == "$task",
          "async entry synthesis");
  crux::SyntaxLayout layout;
  const auto written = crux::Parse(source, tokens, {.layout = &layout});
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
  const auto module = crux::Parse(source, crux::Lex(source));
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
    crux::Lex(unterminated);
    throw std::runtime_error("accepted unterminated string");
  } catch (const crux::Stop&) {
    const auto& error = unterminated.diagnostics.at(0);
    Require(error.code == "E0007" && At(error.span, 32, 46) &&
                error.message == "unterminated text literal",
            "lexer error code, message and span");
  }
}

void CheckRecoverySites() {
  crux::Source members{"members.agni",
                       "module demo; interface I { fn bad(:i32); fn "
                       "other(:i32); fn good(); } fn next() {}",
                       {}};
  const auto module = crux::Parse(members, crux::Lex(members));
  const auto& interface = module.interfaces.at(0);
  Require(interface.poisoned && interface.placeholder &&
              interface.requirements.size() == 1 &&
              interface.requirements.front().name == "good" &&
              module.functions.size() == 1 &&
              module.functions.front().name == "next",
          "resume inside a poisoned interface");
  Require(members.diagnostics.size() == 2 &&
              members.diagnostics[0].code == "E0003" &&
              At(members.diagnostics[0].span, 34, 35) &&
              members.diagnostics[1].code == "E0003" &&
              At(members.diagnostics[1].span, 50, 51),
          "member diagnostic order");

  crux::Source declarations{
      "declarations.agni", "module demo; fn broken(:i32) {} fn next() {}", {}};
  const auto partial = crux::Parse(declarations, crux::Lex(declarations));
  Require(partial.functions.size() == 2 && partial.functions[0].poisoned &&
              partial.functions[0].name == "broken" &&
              partial.functions[1].name == "next" &&
              declarations.diagnostics.size() == 1 &&
              At(declarations.diagnostics.front().span, 23, 24),
          "retain failed declaration");

  crux::Source statements{"statements.agni",
                          "module demo; fn first() { let x = 1 < 2 < 3; 1 = 2; "
                          "return; } fn next() {}",
                          {}};
  const auto body = crux::Parse(statements, crux::Lex(statements));
  Require(body.functions.at(0).partial_body && body.functions[0].body &&
              body.functions[0].body->statements.size() == 1 &&
              body.functions[0].body->statements.front()->kind ==
                  crux::Stmt::Return &&
              statements.diagnostics.size() == 2 &&
              statements.diagnostics[0].code == "E0004" &&
              At(statements.diagnostics[0].span, 40, 41) &&
              statements.diagnostics[1].code == "E0106" &&
              At(statements.diagnostics[1].span, 45, 46),
          "continue after comparison and assignment errors");

  crux::Source nested{"nested.agni",
                      "module demo; fn first() { return if a { let x = ; 1 } "
                      "else { 2 }; } fn next() {}",
                      {}};
  const auto arms = crux::Parse(nested, crux::Lex(nested));
  const auto& statement = arms.functions.at(0).body->statements.at(0);
  Require(statement->expr && At(statement->expr->span, 33, 64) &&
              arms.functions.at(1).name == "next" &&
              nested.diagnostics.size() == 1 &&
              At(nested.diagnostics.front().span, 48, 49),
          "retain tail expression after if-arm recovery");
}

void CheckRecoveryLimit() {
  struct RestoreLimit {
    std::size_t saved = crux::error_limit();
    ~RestoreLimit() { crux::set_error_limit(saved); }
  } restore;
  crux::set_error_limit(1);
  auto stopped = [](crux::Source& source) {
    try {
      crux::Parse(source, crux::Lex(source));
    } catch (const crux::Stop&) {
      return;
    }
    throw std::runtime_error("fatal parse resumed");
  };
  crux::Source statement{
      "limit.agni", "module demo; fn broken() { let x = ; } fn next() {}", {}};
  stopped(statement);
  Require(statement.diagnostics.size() == 2 &&
              statement.diagnostics[0].code == "E0003" &&
              At(statement.diagnostics[0].span, 35, 36) &&
              statement.diagnostics[1].code == "E0002" &&
              At(statement.diagnostics[1].span, 37, 38),
          "statement cutoff reports at next token");
  crux::Source member{
      "limit.agni",
      "module demo; interface I { fn bad(:i32); fn good(); } fn next() {}",
      {}};
  stopped(member);
  Require(member.diagnostics.size() == 2 &&
              member.diagnostics[0].code == "E0003" &&
              At(member.diagnostics[0].span, 34, 35) &&
              member.diagnostics[1].code == "E0002" &&
              At(member.diagnostics[1].span, 34, 35),
          "member cutoff precedes resynchronization");
  crux::Source fatal{
      "fatal.agni",
      R"(module demo; bench "probe"(b: &mut test::Bencher) { yield 1; } fn next() {})",
      {}};
  stopped(fatal);
  Require(fatal.diagnostics.size() == 1 &&
              fatal.diagnostics[0].code == "E0901" &&
              At(fatal.diagnostics[0].span, 52, 57),
          "fatal diagnostics take precedence over the cutoff");
}

void CheckNesting() {
  const auto limit = crux::GetDepthLimits().nesting;
  crux::Source source{
      "depth.agni",
      "module demo; fn f() { let x = " + std::string(limit + 5, '(') + "1" +
          std::string(limit + 5, ')') + "; }",
      {}};
  try {
    crux::Parse(source, crux::Lex(source));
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
  CheckScanReport();
  CheckInterpolation();
  CheckLazyBodies();
  CheckEntry();
  CheckRecovery();
  CheckRecoverySites();
  CheckRecoveryLimit();
  CheckNesting();
}
