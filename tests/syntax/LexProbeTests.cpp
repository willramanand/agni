// S1 slices 1-2 (history.md#crux-fmt-s1): dumps the C++ lexer's piece stream
// for one file as
// `<kind> <start> <end>` lines (tokens in Token::Kind numbering, End included;
// trivia as 8 + Trivia::Kind, merged in source order) so tests/test_fmt_cx.py
// can compare it with the Crux formatter lexer in tools/fmt-cx/. On a lex
// error: `error <code> <start> <end>`, exit 1.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <fstream>
#include <ios>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

#include "model/Ast.hpp"
#include "model/Module.hpp"
#include "source/SourceFile.hpp"
#include "stack.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Lexer.hpp"
#include "syntax/Parser.hpp"
#include "syntax/Token.hpp"
#include "syntax/Trivia.hpp"

namespace
{
// Copy of the formatter's `statement_ends` walk (src/format/formatter.cc,
// file-local there): statement `match` ends + `@target` annotation ends, the
// bytes after which the Writer breaks the line.
void StatementEnds(const Agni::Stmt& statement, std::vector<size_t>& ends);
void ExpressionEnds(const Agni::Expr& expression, std::vector<size_t>& ends)
{
    for (const auto& argument : expression.m_Args)
    {
        ExpressionEnds(*argument, ends);
    }
    for (const auto& arm : expression.m_Arms)
    {
        if (arm->m_Expr)
        {
            ExpressionEnds(*arm->m_Expr, ends);
        }
        if (arm->m_Body)
        {
            StatementEnds(*arm->m_Body, ends);
        }
    }
}
void StatementEnds(const Agni::Stmt& statement, std::vector<size_t>& ends)
{
    if (statement.m_Kind == Agni::Stmt::Kind::Match && !statement.m_IfLetPattern)
    {
        ends.push_back(statement.m_Expr->m_Span.m_End);
    }
    for (const auto& child : statement.m_Statements)
    {
        StatementEnds(*child, ends);
    }
    for (const auto* child :
         {statement.m_Body.Get(), statement.m_Otherwise.Get(), statement.m_Init.Get(), statement.m_Increment.Get()})
    {
        if (child)
        {
            StatementEnds(*child, ends);
        }
    }
    for (const auto* expression : {statement.m_Expr.Get(), statement.m_Place.Get(), statement.m_Condition.Get()})
    {
        if (expression)
        {
            ExpressionEnds(*expression, ends);
        }
    }
}
auto ModuleEnds(const Agni::Module& module) -> std::vector<size_t>
{
    std::vector<size_t> ends;
    for (const auto& function : module.m_Functions)
    {
        StatementEnds(*function.m_Body, ends);
    }
    for (const auto& interface : module.m_Interfaces)
    {
        for (const auto& requirement : interface.m_Requirements)
        {
            if (requirement.m_Body)
            {
                StatementEnds(*requirement.m_Body, ends);
            }
        }
    }
    for (const auto& constant : module.m_Constants)
    {
        ExpressionEnds(*constant.m_Expr, ends);
    }
    auto annotationEnds = [&](const auto& declarations)
    {
        for (const auto& declaration : declarations)
        {
            if constexpr (requires { declaration.target_conditions; })
            {
                for (const auto& condition : declaration.target_conditions)
                {
                    ends.push_back(condition.span.m_End);
                }
            }
            if constexpr (requires { declaration.annotations; })
            {
                for (const auto& annotation : declaration.annotations)
                {
                    ends.push_back(annotation.span.m_End);
                }
            }
            if constexpr (requires { declaration.user_annotations; })
            {
                for (const auto& annotation : declaration.user_annotations)
                {
                    ends.push_back(annotation.span.m_End);
                }
            }
        }
    };
    for (const auto& condition : module.m_TargetConditions)
    {
        ends.push_back(condition.m_Span.m_End);
    }
    annotationEnds(module.m_Imports);
    annotationEnds(module.m_Functions);
    annotationEnds(module.m_Structures);
    for (const auto& structure : module.m_Structures)
    {
        annotationEnds(structure.m_Fields);
    }
    annotationEnds(module.m_Enumerations);
    for (const auto& enumeration : module.m_Enumerations)
    {
        for (const auto& variant : enumeration.m_Variants)
        {
            for (const auto& annotation : variant.m_UserAnnotations)
            {
                ends.push_back(annotation.m_Span.m_End);
            }
            for (const auto& field : variant.m_Fields)
            {
                for (const auto& annotation : field.m_UserAnnotations)
                {
                    ends.push_back(annotation.m_Span.m_End);
                }
            }
        }
    }
    annotationEnds(module.m_Constants);
    annotationEnds(module.m_Globals);
    annotationEnds(module.m_Aliases);
    annotationEnds(module.m_Interfaces);
    // IS1 C2: conformance statements + `type T.Name` items (list items repeat
    // their struct's).
    for (const auto& conformance : module.m_Conformances)
    {
        if (conformance.m_Statement)
        {
            for (const auto& condition : conformance.m_TargetConditions)
            {
                ends.push_back(condition.m_Span.m_End);
            }
        }
    }
    annotationEnds(module.m_AssociatedDefinitions);
    annotationEnds(module.m_StaticAsserts);
    for (const auto& global : module.m_Globals)
    {
        if (global.m_Initializer)
        { // null for `extern C let / var`
            ExpressionEnds(*global.m_Initializer, ends);
        }
    }
    std::sort(ends.begin(), ends.end());
    ends.erase(std::unique(ends.begin(), ends.end()), ends.end());
    return ends;
}
// `--roles` (S1 slice 3): the parser's SyntaxLayout as `r <byte> <role>` lines
// (roles sorted by byte), then `s <byte>` per logical token split (a logical
// token starting where no lexer token does: the rest of a split `>>` / `>=`). A
// lex or parse error: `error <code> <start> <end>`.
auto DumpRoles(Agni::Source& source) -> int
{
    std::vector<Agni::Token> tokens;
    Agni::SyntaxLayout layout;
    Agni::Module module;
    if (!source.TryValidate() || !Agni::TryLex(source, tokens) ||
        !Agni::TryParse(source, tokens, module, {.m_Layout = &layout}) || !source.m_Diagnostics.empty())
    {
        if (source.m_Diagnostics.empty())
        {
            std::fprintf(stderr, "parse stopped without a diagnostic\n");
            return 2;
        }
        const auto& error = source.m_Diagnostics.front();
        std::printf("error %d %zu %zu\n", static_cast<int>(std::strtol(error.m_Code.c_str() + 1, nullptr, 10)),
                    error.m_Span.m_Start, error.m_Span.m_End);
        return 1;
    }
    // `e <byte>` (S1 slice 5): statement ends, sorted, duplicates dropped (impl
    // methods repeat their impl's annotation ends).
    for (const size_t end : ModuleEnds(module))
    {
        std::printf("e %zu\n", end);
    }
    for (const auto& [k_Byte, k_Role] : layout.m_Roles)
    {
        std::printf("r %zu %d\n", k_Byte, static_cast<int>(k_Role));
    }
    size_t lexed = 0;
    for (const auto& token : layout.m_Tokens)
    {
        while (lexed < tokens.size() && tokens[lexed].m_Span.m_Start < token.m_Span.m_Start)
        {
            ++lexed;
        }
        if (lexed == tokens.size() || tokens[lexed].m_Span.m_Start != token.m_Span.m_Start)
        {
            std::printf("s %zu\n", token.m_Span.m_Start);
        }
    }
    return 0;
}
} // namespace

// A throw (iostream, allocation) is a clean failure, never an escaped exception
// (clang-tidy bugprone-exception-escape).
auto main(int argc, char** argv) -> int
try
{
    const bool k_Roles = argc == 3 && std::string_view(argv[1]) == "--roles";
    if (argc != 2 && !k_Roles)
    {
        std::fprintf(stderr, "usage: crux-lex-probe [--roles] <file.agni>\n");
        return 2;
    }
    const char* file = argv[argc - 1];
    std::ifstream in(file, std::ios::binary);
    if (!in)
    {
        std::fprintf(stderr, "cannot read %s\n", file);
        return 2;
    }
    Agni::Source source{file, std::string(std::istreambuf_iterator<char>(in), {}), {}};
    if (k_Roles)
    {
        return Agni::run_on_frontend_stack(
            [&]
            {
                return DumpRoles(source);
            });
    }
    // Tokens and trivia merged in source order; trivia kind = 8 + Trivia::Kind.
    std::vector<Agni::Trivia> trivia;
    std::vector<Agni::Token> tokens;
    if (!source.TryValidate() || !Agni::TryLex(source, tokens, &trivia))
    {
        // `error <code number> <start> <end>`: the first diagnostic (E0007 -> 7)
        // and its span.
        if (source.m_Diagnostics.empty())
        {
            std::fprintf(stderr, "lex stopped without a diagnostic\n");
            return 2;
        }
        const auto& error = source.m_Diagnostics.front();
        std::printf("error %d %zu %zu\n", static_cast<int>(std::strtol(error.m_Code.c_str() + 1, nullptr, 10)),
                    error.m_Span.m_Start, error.m_Span.m_End);
        std::fprintf(stderr, "lex error %s\n", error.m_Code.c_str());
        return 1;
    }
    size_t nextTrivia = 0;
    for (const auto& token : tokens)
    {
        while (nextTrivia < trivia.size() && trivia[nextTrivia].m_Span.m_Start < token.m_Span.m_Start + 1)
        {
            const auto& piece = trivia[nextTrivia++];
            std::printf("%d %zu %zu\n", 8 + static_cast<int>(piece.m_Kind), piece.m_Span.m_Start, piece.m_Span.m_End);
        }
        std::printf("%d %zu %zu\n", static_cast<int>(token.m_Kind), token.m_Span.m_Start, token.m_Span.m_End);
    }
    return 0;
}
catch (const std::exception& error)
{
    std::fprintf(stderr, "crux-lex-probe: %s\n", error.what());
    return 2;
}
catch (...)
{
    std::fprintf(stderr, "crux-lex-probe: unknown exception\n");
    return 2;
}
