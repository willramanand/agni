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

namespace Agni
{

using SyntaxInternal::Parser;
using SyntaxInternal::TryLexRange;

namespace
{
auto TryParseImpl(Source& source, const std::vector<Token>& tokens, ParseOptions options, bool declOnlyBodies,
                  Module& out) -> bool
{
    if (tokens.empty() || tokens.back().m_Kind != Token::Kind::End)
    {
        return false;
    }
    auto arena = std::make_shared<AstArena>();
    Module result;
    {
        const AstArenaScope k_Scope(arena.get());
        Parser parser(source, tokens, options.m_Layout, declOnlyBodies, options.m_LanguageMode);
        result = parser.ParseModule();
        if (parser.Stopped())
        {
            return false;
        }
        result.m_LanguageMode = options.m_LanguageMode;
        result.m_Embeds = parser.TakeEmbeds();
        result.m_ConditionBlocks = parser.TakeConditionBlocks();
        SyntaxInternal::FinishModule(result, tokens, parser.ParsedTextLiterals(), parser.ParsedCTextLiterals(),
                                     options.m_Layout != nullptr);
        if (options.m_ScanReport)
        {
            *options.m_ScanReport << "type-scan " << parser.TypeScanTokens() << '\n';
            *options.m_ScanReport << "statement-scan " << parser.StatementScanTokens() << '\n';
        }
    }
    result.m_Arena = std::move(arena);
    out = std::move(result);
    return true;
}
} // namespace
auto TryParse(Source& source, const std::vector<Token>& tokens, Module& out, ParseOptions options) -> bool
{
    return TryParseImpl(source, tokens, options, false, out);
}
auto Parse(Source& source, const std::vector<Token>& tokens, ParseOptions options) -> Module
{
    Module out;
    if (!TryParse(source, tokens, out, options))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}
auto TryValidateLexParse(Source& source, std::vector<Trivia>* trivia, ParseOptions options, Module& out) noexcept
    -> bool
{
    if (!source.TryValidate())
    {
        return false;
    }
    std::vector<Token> tokens;
    if (!TryLex(source, tokens, trivia))
    {
        return false;
    }
    return TryParse(source, tokens, out, options);
}
auto TryParseDeclOnly(Source& source, const std::vector<Token>& tokens, Module& out, ParseOptions options) -> bool
{
    return TryParseImpl(source, tokens, options, true, out);
}
auto ParseDeclOnly(Source& source, const std::vector<Token>& tokens, ParseOptions options) -> Module
{
    Module out;
    if (!TryParseDeclOnly(source, tokens, out, options))
    {
        SetThreadBail(ThreadBailKind::Stop);
    }
    return out;
}
auto ParseLazyBody(Source& source, Function& f, LanguageMode mode) -> bool
{
    const Span k_Span = f.m_LazyBody;
    if (k_Span.m_End <= k_Span.m_Start || k_Span.m_End > source.m_Text.size())
    {
        return false;
    }
    const size_t k_Diagnostics = source.m_Diagnostics.size();
    const size_t k_Warnings = source.m_Warnings.size();
    S body;
    std::vector<Token> tokens;
    if (TryLexRange(source, k_Span.m_Start, k_Span.m_End, nullptr, tokens) &&
        tokens.back().m_Span.m_Start == k_Span.m_End)
    {
        Parser parser(source, tokens, nullptr, false, mode);
        body = parser.ParseLazyBody(f);
        if (parser.Stopped())
        {
            body = nullptr;
        }
    }
    if (!body || source.m_Diagnostics.size() != k_Diagnostics || source.m_Warnings.size() != k_Warnings ||
        body->m_Span.m_Start != k_Span.m_Start || body->m_Span.m_End != k_Span.m_End)
    {
        source.m_Diagnostics.resize(k_Diagnostics);
        source.m_Warnings.resize(k_Warnings);
        return false;
    }
    f.m_Body = std::move(body);
    f.m_LazyBody = {};
    return true;
}

} // namespace Agni
