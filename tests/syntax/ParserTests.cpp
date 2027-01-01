#include "syntax/Parser.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <utility>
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

namespace
{

void Require(bool condition, const char* message)
{
    if (!condition)
    {
        std::fprintf(stderr, "%s\n", message);
        std::exit(1);
    }
}

auto At(Agni::Span span, std::size_t start, std::size_t end) -> bool
{
    return span.m_Start == start && span.m_End == end;
}

void CheckScanReport()
{
    Agni::Source source{"scan.agni", "module demo; fn main() {}", {}};
    std::vector<Agni::Token> tokens;
    Require(Agni::TryLex(source, tokens), "lex scan fixture");
    std::ostringstream report;
    Agni::Module parsed;
    Require(Agni::TryParse(source, tokens, parsed, {.m_ScanReport = &report}), "parse scan fixture with report");
    Require(Agni::TryParse(source, tokens, parsed, {.m_ScanReport = nullptr}), "parse scan fixture without report");
    Require(Agni::TryParseDeclOnly(source, tokens, parsed, {.m_ScanReport = &report}), "parse decl-only scan fixture");
    Require(report.str() == "type-scan 0\nstatement-scan 0\n"
                            "type-scan 0\nstatement-scan 0\n",
            "parse scan sink or count changed");
}

void CheckInterpolation()
{
    Agni::Source source{"format.agni", "// note\n$\"a {x + 2:04} b\"", {}};
    std::vector<Agni::Trivia> trivia;
    const auto k_Tokens = Agni::Lex(source, &trivia);
    Require(trivia.size() == 2 && trivia[0].m_Kind == Agni::Trivia::Kind::LineComment && At(trivia[0].m_Span, 0, 7) &&
                trivia[1].m_Kind == Agni::Trivia::Kind::Whitespace && At(trivia[1].m_Span, 7, 8),
            "comment and newline spans");
    Require(k_Tokens.size() == 2 && k_Tokens.front().m_Kind == Agni::Token::Kind::Text &&
                k_Tokens.front().m_Text == source.m_Text.substr(8) && At(k_Tokens.front().m_Span, 8, 25) &&
                k_Tokens.back().m_Kind == Agni::Token::Kind::End && At(k_Tokens.back().m_Span, 25, 25),
            "interpolation token and EOF spans");
    const auto k_Holes = Agni::InterpolationHoles(source, 8);
    Require(k_Holes.size() == 1 && k_Holes[0].m_Open == 12 && k_Holes[0].m_Split == 18 && k_Holes[0].m_Close == 21,
            "interpolation format boundary");
    const auto k_Inner = Agni::LexInterpolationHole(source, 13, 18);
    Require(k_Inner.size() == 4 && k_Inner[0].m_Text == "x" && k_Inner[1].m_Text == "+" && k_Inner[2].m_Text == "2" &&
                At(k_Inner[1].m_Span, 15, 16) && At(k_Inner.back().m_Span, 18, 18),
            "interpolation absolute offsets");

    // CR-273: byte hex literals (including closing brace byte 0x7d) lex identically inside and
    // outside interpolation holes while preserving escaped braces.
    {
        Agni::Source byteSrc{
            "byte_interp.agni", R"(module demo; fn f() { let a = b'\x7d'; let s = $"{{{b'\x7d'}}}"; })", {}};
        std::vector<Agni::Token> byteTokens;
        Agni::Module byteMod;
        Require(Agni::TryLex(byteSrc, byteTokens) && Agni::TryParse(byteSrc, byteTokens, byteMod) &&
                    byteSrc.m_Diagnostics.empty(),
                "CR-273: hex byte literal inside interpolation with escaped braces");
        const auto k_LitPos = byteSrc.m_Text.find("$\"");
        std::vector<Agni::InterpolationHole> byteHoles;
        Require(Agni::TryInterpolationHoles(byteSrc, k_LitPos, byteHoles) && byteHoles.size() == 1,
                "CR-273: single interpolation hole with byte literal");
        const auto k_HoleTokens = Agni::LexInterpolationHole(byteSrc, byteHoles[0].m_Open + 1, byteHoles[0].m_Split);
        Require(k_HoleTokens.size() == 2 && k_HoleTokens[0].m_Kind == Agni::Token::Kind::Char &&
                    k_HoleTokens[0].m_Text == "b'\\x7d'",
                "CR-273: byte literal token inside hole matches outside");
    }

    // CR-274: parser-confirmed generic type-argument commas stay inside the hole expression,
    // while comparison and alignment commas split at the right boundary.
    {
        const auto k_SplitOf = [](const std::string& literal) -> std::pair<std::string, std::string>
        {
            Agni::Source src{"interp_generic.agni", literal, {}};
            std::vector<Agni::Token> toks;
            Require(Agni::TryLex(src, toks), "CR-274: lex interpolated literal");
            std::vector<Agni::InterpolationHole> holes;
            Require(Agni::TryInterpolationHoles(src, 0, holes) && holes.size() == 1, "CR-274: one interpolation hole");
            const auto& h = holes[0];
            return {literal.substr(h.m_Open + 1, h.m_Split - (h.m_Open + 1)),
                    literal.substr(h.m_Split, h.m_Close - h.m_Split)};
        };
        const auto k_Call = k_SplitOf(R"($"{pair<i32, i64>(1, 2)}")");
        Require(k_Call.first == "pair<i32, i64>(1, 2)" && k_Call.second.empty(),
                "CR-274: two-argument generic call keeps type-arg comma");
        const auto k_Nested = k_SplitOf(R"($"{pair<i32, Vec<u8, 4>>(1, 2), 10:x}")");
        Require(k_Nested.first == "pair<i32, Vec<u8, 4>>(1, 2)" && k_Nested.second == ", 10:x",
                "CR-274: nested generic call splits at alignment comma");
        const auto k_CmpAlign = k_SplitOf(R"($"{a < b, 10}")");
        Require(k_CmpAlign.first == "a < b" && k_CmpAlign.second == ", 10",
                "CR-274: comparison splits at explicit alignment comma");
        const auto k_CmpRight = k_SplitOf(R"($"{a < b, c > d}")");
        Require(k_CmpRight.first == "a < b" && k_CmpRight.second == ", c > d",
                "CR-274: non-generic angle brackets do not swallow comma");
        const auto k_CallCmp = k_SplitOf(R"($"{pair<i32, i64>(a < b, c > d), 8}")");
        Require(k_CallCmp.first == "pair<i32, i64>(a < b, c > d)" && k_CallCmp.second == ", 8",
                "CR-274: generic call with comparison args splits at alignment");
        const auto k_CallFmt = k_SplitOf(R"($"{pair<i32, i64>(1, 2):x}")");
        Require(k_CallFmt.first == "pair<i32, i64>(1, 2)" && k_CallFmt.second == ":x",
                "CR-274: generic call with format specifier");
    }
}

void CheckFunction(const Agni::Function& fn)
{
    Require(fn.m_Name == "calc" && At(fn.m_Span, 13, 59) && fn.m_Parameters.size() == 1 &&
                fn.m_Parameters[0].m_Name == "x" && fn.m_Parameters[0].m_Type.m_Name == "i32" &&
                fn.m_Result.m_Name == "i32",
            "declaration and signature");
    Require(fn.m_Body && At(fn.m_Body->m_Span, 38, 59) && fn.m_Body->m_Statements.size() == 1 &&
                fn.m_Body->m_Statements[0]->m_Kind == Agni::Stmt::Kind::Return,
            "function body");
    const auto& expr = fn.m_Body->m_Statements[0]->m_Expr;
    Require(expr && expr->m_Kind == Agni::Expr::Kind::Binary && expr->m_Text == "+" && At(expr->m_Span, 47, 56) &&
                expr->m_Args.size() == 2 && expr->m_Args[0]->m_Text == "x" &&
                expr->m_Args[1]->m_Kind == Agni::Expr::Kind::Binary && expr->m_Args[1]->m_Text == "*" &&
                expr->m_Args[1]->m_Args.size() == 2 && expr->m_Args[1]->m_Args[0]->m_Text == "2" &&
                expr->m_Args[1]->m_Args[1]->m_Text == "3",
            "arithmetic precedence and expression span");
}

void CheckLazyBodies()
{
    Agni::Source source{"unit.agni", "module demo; pub fn calc(x: i32): i32 { return x + 2 * 3; }", {}};
    std::vector<Agni::Token> tokens;
    Require(Agni::TryLex(source, tokens), "lex lazy fixture");
    Agni::Module full;
    Require(Agni::TryParse(source, tokens, full), "parse lazy fixture");
    Require(full.m_Name == "demo" && full.m_Functions.size() == 1 && full.m_Functions.front().m_BodyPortable,
            "portable free function");
    CheckFunction(full.m_Functions.front());
    Agni::Module declaration;
    Require(Agni::TryParseDeclOnly(source, tokens, declaration), "parse decl-only lazy fixture");
    auto& fn = declaration.m_Functions.at(0);
    Require(At(fn.m_LazyBody, 38, 59) && fn.m_Body && fn.m_Body->m_Statements.empty(), "skipped declaration body");
    const auto k_Skipped = Agni::LexSkipping(source, {fn.m_LazyBody});
    if (!k_Skipped)
    {
        Require(false, "lazy lexer range and invalid end");
        return;
    }
    Require(k_Skipped->size() >= 2 && (*k_Skipped)[k_Skipped->size() - 2].m_Text == Agni::k_LazyBodyText &&
                !Agni::LexSkipping(source, {{38, 60}}),
            "lazy lexer range and invalid end");
    Agni::Module replay;
    Require(Agni::TryParse(source, *k_Skipped, replay), "parse lazy replay");
    auto& pending = replay.m_Functions.at(0);
    const auto* original = pending.m_Body.Get();
    source.m_Text[47] = ')';
    {
        const Agni::AstArenaScope k_Scope(replay.m_Arena.get());
        Require(!Agni::ParseLazyBody(source, pending) && pending.m_Body.Get() == original &&
                    At(pending.m_LazyBody, 38, 59) && source.m_Diagnostics.empty() && source.m_Warnings.empty(),
                "failed lazy parse rolls back");
        source.m_Text[47] = 'x';
        Require(Agni::ParseLazyBody(source, pending) && At(pending.m_LazyBody, 0, 0), "lazy body materialization");
    }
    CheckFunction(pending);
}

void CheckEntry()
{
    Agni::Source source{"entry.agni", "module demo; async fn main() {}", {}};
    std::vector<Agni::Token> tokens;
    Require(Agni::TryLex(source, tokens), "lex entry fixture");
    Agni::Module module;
    Require(Agni::TryParse(source, tokens, module), "parse entry fixture");
    Require(module.m_Functions.size() == 2 && module.m_Functions[0].m_Name == "$main_op" &&
                module.m_Functions[1].m_Name == "main" && module.m_Functions[1].m_Body &&
                At(module.m_Functions[1].m_Body->m_Span, 13, 31) && module.m_Imports.size() == 1 &&
                module.m_Imports[0].m_Alias == "$task",
            "async entry synthesis");
    Agni::SyntaxLayout layout;
    Agni::Module written;
    Require(Agni::TryParse(source, tokens, written, {.m_Layout = &layout}), "parse entry layout fixture");
    Require(source.m_Diagnostics.empty() && written.m_Functions.size() == 1 &&
                written.m_Functions.front().m_Name == "main" && written.m_Imports.empty() &&
                layout.m_Tokens.size() == 10,
            "formatter sees only written entry");
}

void CheckRecovery()
{
    Agni::Source source{"recover.agni",
                        "module demo; fn broken() { let x = ; } fn also() { let "
                        "y = ; } fn next() {}",
                        {}};
    std::vector<Agni::Token> tokens;
    Agni::Module module;
    Require(Agni::TryLex(source, tokens) && Agni::TryParse(source, tokens, module), "parse recovery fixture");
    Require(module.m_Functions.size() == 3 && module.m_Functions.back().m_Name == "next" &&
                At(module.m_Functions.back().m_Span, 63, 75) && source.m_Diagnostics.size() == 2,
            "resume after malformed statements");
    for (std::size_t i = 0; i < 2; ++i)
    {
        const auto& error = source.m_Diagnostics[i];
        Require(error.m_Code == "E0003" && error.m_Message == "expected expression" &&
                    At(error.m_Span, 35 + i * 24, 36 + i * 24),
                "recovered error code, message and span");
    }
    Agni::Source unterminated{"text.agni", "module demo; fn bad() { let x = \"unfinished; }", {}};
    std::vector<Agni::Token> badTokens;
    Require(!Agni::TryLex(unterminated, badTokens), "accepted unterminated string");
    const auto& error = unterminated.m_Diagnostics.at(0);
    Require(error.m_Code == "E0007" && At(error.m_Span, 32, 46) && error.m_Message == "unterminated text literal",
            "lexer error code, message and span");
}

void CheckRecoverySites()
{
    Agni::Source members{"members.agni",
                         "module demo; interface I { fn bad(:i32); fn "
                         "other(:i32); fn good(); } fn next() {}",
                         {}};
    std::vector<Agni::Token> memberTokens;
    Agni::Module module;
    Require(Agni::TryLex(members, memberTokens) && Agni::TryParse(members, memberTokens, module),
            "parse member recovery fixture");
    const auto& interface = module.m_Interfaces.at(0);
    Require(interface.m_Poisoned && interface.m_Placeholder && interface.m_Requirements.size() == 1 &&
                interface.m_Requirements.front().m_Name == "good" && module.m_Functions.size() == 1 &&
                module.m_Functions.front().m_Name == "next",
            "resume inside a poisoned interface");
    Require(members.m_Diagnostics.size() == 2 && members.m_Diagnostics[0].m_Code == "E0003" &&
                At(members.m_Diagnostics[0].m_Span, 34, 35) && members.m_Diagnostics[1].m_Code == "E0003" &&
                At(members.m_Diagnostics[1].m_Span, 50, 51),
            "member diagnostic order");

    Agni::Source declarations{"declarations.agni", "module demo; fn broken(:i32) {} fn next() {}", {}};
    std::vector<Agni::Token> declTokens;
    Agni::Module partial;
    Require(Agni::TryLex(declarations, declTokens) && Agni::TryParse(declarations, declTokens, partial),
            "parse declaration recovery fixture");
    Require(partial.m_Functions.size() == 2 && partial.m_Functions[0].m_Poisoned &&
                partial.m_Functions[0].m_Name == "broken" && partial.m_Functions[1].m_Name == "next" &&
                declarations.m_Diagnostics.size() == 1 && At(declarations.m_Diagnostics.front().m_Span, 23, 24),
            "retain failed declaration");

    Agni::Source statements{"statements.agni",
                            "module demo; fn first() { let x = 1 < 2 < 3; 1 = 2; "
                            "return; } fn next() {}",
                            {}};
    std::vector<Agni::Token> stmtTokens;
    Agni::Module body;
    Require(Agni::TryLex(statements, stmtTokens) && Agni::TryParse(statements, stmtTokens, body),
            "parse statement recovery fixture");
    Require(body.m_Functions.at(0).m_PartialBody && body.m_Functions[0].m_Body &&
                body.m_Functions[0].m_Body->m_Statements.size() == 1 &&
                body.m_Functions[0].m_Body->m_Statements.front()->m_Kind == Agni::Stmt::Kind::Return &&
                statements.m_Diagnostics.size() == 2 && statements.m_Diagnostics[0].m_Code == "E0004" &&
                At(statements.m_Diagnostics[0].m_Span, 40, 41) && statements.m_Diagnostics[1].m_Code == "E0106" &&
                At(statements.m_Diagnostics[1].m_Span, 45, 46),
            "continue after comparison and assignment errors");

    Agni::Source nested{"nested.agni",
                        "module demo; fn first() { return if a { let x = ; 1 } "
                        "else { 2 }; } fn next() {}",
                        {}};
    std::vector<Agni::Token> nestedTokens;
    Agni::Module arms;
    Require(Agni::TryLex(nested, nestedTokens) && Agni::TryParse(nested, nestedTokens, arms),
            "parse nested recovery fixture");
    const auto& statement = arms.m_Functions.at(0).m_Body->m_Statements.at(0);
    Require(statement->m_Expr && At(statement->m_Expr->m_Span, 33, 64) && arms.m_Functions.at(1).m_Name == "next" &&
                nested.m_Diagnostics.size() == 1 && At(nested.m_Diagnostics.front().m_Span, 48, 49),
            "retain tail expression after if-arm recovery");
}

void CheckRecoveryLimit()
{
    struct RestoreLimit
    {
        std::size_t m_Saved = Agni::ErrorLimit();
        ~RestoreLimit()
        {
            Agni::SetErrorLimit(m_Saved);
        }
    };
    const RestoreLimit k_Restore;
    Agni::SetErrorLimit(1);
    const auto k_Stopped = [](Agni::Source& source)
    {
        std::vector<Agni::Token> tokens;
        Agni::Module module;
        Require(Agni::TryLex(source, tokens) && !Agni::TryParse(source, tokens, module), "fatal parse resumed");
    };
    Agni::Source statement{"limit.agni", "module demo; fn broken() { let x = ; } fn next() {}", {}};
    k_Stopped(statement);
    Require(statement.m_Diagnostics.size() == 2 && statement.m_Diagnostics[0].m_Code == "E0003" &&
                At(statement.m_Diagnostics[0].m_Span, 35, 36) && statement.m_Diagnostics[1].m_Code == "E0002" &&
                At(statement.m_Diagnostics[1].m_Span, 37, 38),
            "statement cutoff reports at next token");
    Agni::Source member{"limit.agni", "module demo; interface I { fn bad(:i32); fn good(); } fn next() {}", {}};
    k_Stopped(member);
    Require(member.m_Diagnostics.size() == 2 && member.m_Diagnostics[0].m_Code == "E0003" &&
                At(member.m_Diagnostics[0].m_Span, 34, 35) && member.m_Diagnostics[1].m_Code == "E0002" &&
                At(member.m_Diagnostics[1].m_Span, 34, 35),
            "member cutoff precedes resynchronization");
    Agni::Source fatal{
        "fatal.agni", R"(module demo; bench "probe"(b: &mut test::Bencher) { yield 1; } fn next() {})", {}};
    k_Stopped(fatal);
    Require(fatal.m_Diagnostics.size() == 1 && fatal.m_Diagnostics[0].m_Code == "E0901" &&
                At(fatal.m_Diagnostics[0].m_Span, 52, 57),
            "fatal diagnostics take precedence over the cutoff");
}

void CheckNesting()
{
    const auto k_Limit = Agni::GetDepthLimits().m_Nesting;
    Agni::Source source{"depth.agni",
                        "module demo; fn f() { let x = " + std::string(k_Limit + 5, '(') + "1" +
                            std::string(k_Limit + 5, ')') + "; }",
                        {}};
    std::vector<Agni::Token> tokens;
    Agni::Module module;
    Require(Agni::TryLex(source, tokens) && !Agni::TryParse(source, tokens, module), "accepted excessive nesting");
    const auto& error = source.m_Diagnostics.at(0);
    Require(error.m_Code == "E0002" && At(error.m_Span, k_Limit + 28, k_Limit + 29) &&
                error.m_Message ==
                    "nesting exceeds the compiler's stack-derived limit of " + std::to_string(k_Limit) + " levels",
            "stack-derived rejection boundary");
}
} // namespace

void CheckParserContracts()
{
    CheckScanReport();
    CheckInterpolation();
    CheckLazyBodies();
    CheckEntry();
    CheckRecovery();
    CheckRecoverySites();
    CheckRecoveryLimit();
    CheckNesting();
}
