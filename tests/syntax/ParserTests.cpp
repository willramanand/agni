#include "syntax/Parser.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#include "base/DepthLimits.hpp"
#include "diagnostics/Diagnostic.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/SourceFile.hpp"
#include "source/SourceLimits.hpp"
#include "source/Span.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace {

void Require(bool condition, const char* message) {
  if (!condition) {
    std::fprintf(stderr, "%s\n", message);
    std::exit(1);
  }
}

bool At(Agni::Span span, std::size_t start, std::size_t end) {
  return span.m_Start == start && span.m_End == end;
}

void CheckScanReport() {
  Agni::Source source{"scan.agni", "module demo; fn main() {}", {}};
  std::vector<Agni::Token> tokens;
  Require(Agni::TryLex(source, tokens), "lex scan fixture");
  std::ostringstream report;
  Agni::Module parsed;
  Require(Agni::TryParse(source, tokens, parsed, {.scan_report = &report}),
          "parse scan fixture with report");
  Require(Agni::TryParse(source, tokens, parsed, {.scan_report = nullptr}),
          "parse scan fixture without report");
  Require(
      Agni::TryParseDeclOnly(source, tokens, parsed, {.scan_report = &report}),
      "parse decl-only scan fixture");
  Require(report.str() ==
              "type-scan 0\nstatement-scan 0\n"
              "type-scan 0\nstatement-scan 0\n",
          "parse scan sink or count changed");
}

void CheckInterpolation() {
  Agni::Source source{"format.agni", "// note\n$\"a {x + 2:04} b\"", {}};
  std::vector<Agni::Trivia> trivia;
  const auto tokens = Agni::Lex(source, &trivia);
  Require(trivia.size() == 2 && trivia[0].kind == Agni::Trivia::kLineComment &&
              At(trivia[0].span, 0, 7) &&
              trivia[1].kind == Agni::Trivia::kWhitespace &&
              At(trivia[1].span, 7, 8),
          "comment and newline spans");
  Require(tokens.size() == 2 && tokens.front().kind == Agni::Token::kText &&
              tokens.front().text == source.m_Text.substr(8) &&
              At(tokens.front().span, 8, 25) &&
              tokens.back().kind == Agni::Token::kEnd &&
              At(tokens.back().span, 25, 25),
          "interpolation token and EOF spans");
  const auto holes = Agni::InterpolationHoles(source, 8);
  Require(holes.size() == 1 && holes[0].open == 12 && holes[0].split == 18 &&
              holes[0].close == 21,
          "interpolation format boundary");
  const auto inner = Agni::LexInterpolationHole(source, 13, 18);
  Require(inner.size() == 4 && inner[0].text == "x" && inner[1].text == "+" &&
              inner[2].text == "2" && At(inner[1].span, 15, 16) &&
              At(inner.back().span, 18, 18),
          "interpolation absolute offsets");
}

void CheckFunction(const Agni::Function& fn) {
  Require(fn.name == "calc" && At(fn.span, 13, 59) &&
              fn.parameters.size() == 1 && fn.parameters[0].name == "x" &&
              fn.parameters[0].type.name == "i32" && fn.result.name == "i32",
          "declaration and signature");
  Require(fn.body && At(fn.body->span, 38, 59) &&
              fn.body->statements.size() == 1 &&
              fn.body->statements[0]->kind == Agni::Stmt::Return,
          "function body");
  const auto& expr = fn.body->statements[0]->expr;
  Require(expr && expr->kind == Agni::Expr::Binary && expr->text == "+" &&
              At(expr->span, 47, 56) && expr->args.size() == 2 &&
              expr->args[0]->text == "x" &&
              expr->args[1]->kind == Agni::Expr::Binary &&
              expr->args[1]->text == "*" && expr->args[1]->args.size() == 2 &&
              expr->args[1]->args[0]->text == "2" &&
              expr->args[1]->args[1]->text == "3",
          "arithmetic precedence and expression span");
}

void CheckLazyBodies() {
  Agni::Source source{
      "unit.agni",
      "module demo; pub fn calc(x: i32): i32 { return x + 2 * 3; }",
      {}};
  std::vector<Agni::Token> tokens;
  Require(Agni::TryLex(source, tokens), "lex lazy fixture");
  Agni::Module full;
  Require(Agni::TryParse(source, tokens, full), "parse lazy fixture");
  Require(full.name == "demo" && full.functions.size() == 1 &&
              full.functions.front().body_portable,
          "portable free function");
  CheckFunction(full.functions.front());
  Agni::Module declaration;
  Require(Agni::TryParseDeclOnly(source, tokens, declaration),
          "parse decl-only lazy fixture");
  auto& fn = declaration.functions.at(0);
  Require(At(fn.lazy_body, 38, 59) && fn.body && fn.body->statements.empty(),
          "skipped declaration body");
  const auto skipped = Agni::LexSkipping(source, {fn.lazy_body});
  Require(skipped && skipped->size() >= 2 &&
              (*skipped)[skipped->size() - 2].text == Agni::kLazyBodyText &&
              !Agni::LexSkipping(source, {{38, 60}}),
          "lazy lexer range and invalid end");
  Agni::Module replay;
  Require(Agni::TryParse(source, *skipped, replay), "parse lazy replay");
  auto& pending = replay.functions.at(0);
  const auto* original = pending.body.get();
  source.m_Text[47] = ')';
  {
    Agni::AstArenaScope scope(replay.arena.get());
    Require(!Agni::ParseLazyBody(source, pending) &&
                pending.body.get() == original &&
                At(pending.lazy_body, 38, 59) && source.m_Diagnostics.empty() &&
                source.m_Warnings.empty(),
            "failed lazy parse rolls back");
    source.m_Text[47] = 'x';
    Require(Agni::ParseLazyBody(source, pending) && At(pending.lazy_body, 0, 0),
            "lazy body materialization");
  }
  CheckFunction(pending);
}

void CheckEntry() {
  Agni::Source source{"entry.agni", "module demo; async fn main() {}", {}};
  std::vector<Agni::Token> tokens;
  Require(Agni::TryLex(source, tokens), "lex entry fixture");
  Agni::Module module;
  Require(Agni::TryParse(source, tokens, module), "parse entry fixture");
  Require(module.functions.size() == 2 &&
              module.functions[0].name == "$main_op" &&
              module.functions[1].name == "main" && module.functions[1].body &&
              At(module.functions[1].body->span, 13, 31) &&
              module.imports.size() == 1 && module.imports[0].alias == "$task",
          "async entry synthesis");
  Agni::SyntaxLayout layout;
  Agni::Module written;
  Require(Agni::TryParse(source, tokens, written, {.layout = &layout}),
          "parse entry layout fixture");
  Require(source.m_Diagnostics.empty() && written.functions.size() == 1 &&
              written.functions.front().name == "main" &&
              written.imports.empty() && layout.tokens.size() == 10,
          "formatter sees only written entry");
}

void CheckRecovery() {
  Agni::Source source{"recover.agni",
                      "module demo; fn broken() { let x = ; } fn also() { let "
                      "y = ; } fn next() {}",
                      {}};
  std::vector<Agni::Token> tokens;
  Agni::Module module;
  Require(Agni::TryLex(source, tokens) &&
              Agni::TryParse(source, tokens, module),
          "parse recovery fixture");
  Require(module.functions.size() == 3 &&
              module.functions.back().name == "next" &&
              At(module.functions.back().span, 63, 75) &&
              source.m_Diagnostics.size() == 2,
          "resume after malformed statements");
  for (std::size_t i = 0; i < 2; ++i) {
    const auto& error = source.m_Diagnostics[i];
    Require(error.m_Code == "E0003" && error.m_Message == "expected expression" &&
                At(error.m_Span, 35 + i * 24, 36 + i * 24),
            "recovered error code, message and span");
  }
  Agni::Source unterminated{
      "text.agni", "module demo; fn bad() { let x = \"unfinished; }", {}};
  std::vector<Agni::Token> bad_tokens;
  Require(!Agni::TryLex(unterminated, bad_tokens),
          "accepted unterminated string");
  const auto& error = unterminated.m_Diagnostics.at(0);
  Require(error.m_Code == "E0007" && At(error.m_Span, 32, 46) &&
              error.m_Message == "unterminated text literal",
          "lexer error code, message and span");
}

void CheckRecoverySites() {
  Agni::Source members{"members.agni",
                       "module demo; interface I { fn bad(:i32); fn "
                       "other(:i32); fn good(); } fn next() {}",
                       {}};
  std::vector<Agni::Token> member_tokens;
  Agni::Module module;
  Require(Agni::TryLex(members, member_tokens) &&
              Agni::TryParse(members, member_tokens, module),
          "parse member recovery fixture");
  const auto& interface = module.interfaces.at(0);
  Require(interface.poisoned && interface.placeholder &&
              interface.requirements.size() == 1 &&
              interface.requirements.front().name == "good" &&
              module.functions.size() == 1 &&
              module.functions.front().name == "next",
          "resume inside a poisoned interface");
  Require(members.m_Diagnostics.size() == 2 &&
              members.m_Diagnostics[0].m_Code == "E0003" &&
              At(members.m_Diagnostics[0].m_Span, 34, 35) &&
              members.m_Diagnostics[1].m_Code == "E0003" &&
              At(members.m_Diagnostics[1].m_Span, 50, 51),
          "member diagnostic order");

  Agni::Source declarations{
      "declarations.agni", "module demo; fn broken(:i32) {} fn next() {}", {}};
  std::vector<Agni::Token> decl_tokens;
  Agni::Module partial;
  Require(Agni::TryLex(declarations, decl_tokens) &&
              Agni::TryParse(declarations, decl_tokens, partial),
          "parse declaration recovery fixture");
  Require(partial.functions.size() == 2 && partial.functions[0].poisoned &&
              partial.functions[0].name == "broken" &&
              partial.functions[1].name == "next" &&
              declarations.m_Diagnostics.size() == 1 &&
              At(declarations.m_Diagnostics.front().m_Span, 23, 24),
          "retain failed declaration");

  Agni::Source statements{"statements.agni",
                          "module demo; fn first() { let x = 1 < 2 < 3; 1 = 2; "
                          "return; } fn next() {}",
                          {}};
  std::vector<Agni::Token> stmt_tokens;
  Agni::Module body;
  Require(Agni::TryLex(statements, stmt_tokens) &&
              Agni::TryParse(statements, stmt_tokens, body),
          "parse statement recovery fixture");
  Require(body.functions.at(0).partial_body && body.functions[0].body &&
              body.functions[0].body->statements.size() == 1 &&
              body.functions[0].body->statements.front()->kind ==
                  Agni::Stmt::Return &&
              statements.m_Diagnostics.size() == 2 &&
              statements.m_Diagnostics[0].m_Code == "E0004" &&
              At(statements.m_Diagnostics[0].m_Span, 40, 41) &&
              statements.m_Diagnostics[1].m_Code == "E0106" &&
              At(statements.m_Diagnostics[1].m_Span, 45, 46),
          "continue after comparison and assignment errors");

  Agni::Source nested{"nested.agni",
                      "module demo; fn first() { return if a { let x = ; 1 } "
                      "else { 2 }; } fn next() {}",
                      {}};
  std::vector<Agni::Token> nested_tokens;
  Agni::Module arms;
  Require(Agni::TryLex(nested, nested_tokens) &&
              Agni::TryParse(nested, nested_tokens, arms),
          "parse nested recovery fixture");
  const auto& statement = arms.functions.at(0).body->statements.at(0);
  Require(statement->expr && At(statement->expr->span, 33, 64) &&
              arms.functions.at(1).name == "next" &&
              nested.m_Diagnostics.size() == 1 &&
              At(nested.m_Diagnostics.front().m_Span, 48, 49),
          "retain tail expression after if-arm recovery");
}

void CheckRecoveryLimit() {
  struct RestoreLimit {
    std::size_t saved = Agni::ErrorLimit();
    ~RestoreLimit() { Agni::SetErrorLimit(saved); }
  } restore;
  Agni::SetErrorLimit(1);
  auto stopped = [](Agni::Source& source) {
    std::vector<Agni::Token> tokens;
    Agni::Module module;
    Require(Agni::TryLex(source, tokens) &&
                !Agni::TryParse(source, tokens, module),
            "fatal parse resumed");
  };
  Agni::Source statement{
      "limit.agni", "module demo; fn broken() { let x = ; } fn next() {}", {}};
  stopped(statement);
  Require(statement.m_Diagnostics.size() == 2 &&
              statement.m_Diagnostics[0].m_Code == "E0003" &&
              At(statement.m_Diagnostics[0].m_Span, 35, 36) &&
              statement.m_Diagnostics[1].m_Code == "E0002" &&
              At(statement.m_Diagnostics[1].m_Span, 37, 38),
          "statement cutoff reports at next token");
  Agni::Source member{
      "limit.agni",
      "module demo; interface I { fn bad(:i32); fn good(); } fn next() {}",
      {}};
  stopped(member);
  Require(member.m_Diagnostics.size() == 2 &&
              member.m_Diagnostics[0].m_Code == "E0003" &&
              At(member.m_Diagnostics[0].m_Span, 34, 35) &&
              member.m_Diagnostics[1].m_Code == "E0002" &&
              At(member.m_Diagnostics[1].m_Span, 34, 35),
          "member cutoff precedes resynchronization");
  Agni::Source fatal{
      "fatal.agni",
      R"(module demo; bench "probe"(b: &mut test::Bencher) { yield 1; } fn next() {})",
      {}};
  stopped(fatal);
  Require(fatal.m_Diagnostics.size() == 1 &&
              fatal.m_Diagnostics[0].m_Code == "E0901" &&
              At(fatal.m_Diagnostics[0].m_Span, 52, 57),
          "fatal diagnostics take precedence over the cutoff");
}

void CheckNesting() {
  const auto limit = Agni::GetDepthLimits().m_Nesting;
  Agni::Source source{
      "depth.agni",
      "module demo; fn f() { let x = " + std::string(limit + 5, '(') + "1" +
          std::string(limit + 5, ')') + "; }",
      {}};
  std::vector<Agni::Token> tokens;
  Agni::Module module;
  Require(Agni::TryLex(source, tokens) &&
              !Agni::TryParse(source, tokens, module),
          "accepted excessive nesting");
  const auto& error = source.m_Diagnostics.at(0);
  Require(error.m_Code == "E0002" && At(error.m_Span, limit + 28, limit + 29) &&
              error.m_Message ==
                  "nesting exceeds the compiler's stack-derived limit of " +
                      std::to_string(limit) + " levels",
          "stack-derived rejection boundary");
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
