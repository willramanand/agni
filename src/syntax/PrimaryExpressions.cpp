#include <algorithm>
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/LexerInternal.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::ParseExpression(int lowest, bool namedInitializer, bool statementMatch, bool allowGuardExit) -> E
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return {};
    }
    const auto k_CheckNoNamedArg = [&]
    {
        if (m_LanguageMode == LanguageMode::Beta2026 && Peek().m_Kind == Token::Kind::Word &&
            m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == ":")
        {
            Fail("E0003", "named arguments are not supported; pass arguments positionally in declaration order",
                 {Peek().m_Span.m_Start, m_Tokens[m_Position + 1].m_Span.m_End});
        }
    };
    E left;
    auto t = Take();
    if (t.m_Text == "fn")
    {
        left = ParseClosureLiteral(t);
        if (m_Stopped)
        {
            return {};
        }
        if (lowest <= 13 && At("("))
        {
            Fail("E0003", "parenthesize a closure literal before calling it", Peek().m_Span);
            return {};
        }
        return left;
    }
    if (m_LanguageMode == LanguageMode::Beta2026 && !m_DisallowShorthandClosure)
    {
        const auto k_Shorthand = ShorthandClosureKind(t);
        if (k_Shorthand == ShorthandClosureForm::InvalidHeader)
        {
            Fail("E0003", "shorthand closures do not accept parameter types or modifiers; use 'fn(...)'", t.m_Span);
            return {};
        }
        if (k_Shorthand != ShorthandClosureForm::None)
        {
            left = ParseShorthandClosure(t, k_Shorthand == ShorthandClosureForm::Parenthesized);
            if (m_Stopped)
            {
                return {};
            }
            if (lowest <= 13 && At("("))
            {
                Fail("E0003", "parenthesize a closure literal before calling it", Peek().m_Span);
                return {};
            }
            return left;
        }
    }
    if (t.m_Text == "async" && (At("|") || At("||")))
    {
        FailNote("E0003", "expected expression", Peek().m_Span,
                 "an async closure is `async fn(x: i32): i32 => ...` (no `|x|` syntax)");
        return {};
    }
    if (t.m_Text == "async" &&
        (At("fn") || (At("gen") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "fn")))
    {
        left = ParseAsyncClosure(t);
        if (m_Stopped)
        {
            return {};
        }
        if (lowest <= 13 && At("("))
        {
            Fail("E0003", "parenthesize a closure literal before calling it", Peek().m_Span);
            return {};
        }
        return left;
    }
    if (t.m_Text == "@" && !At("build"))
    {
        --m_Position;
        if (m_Layout && !m_Layout->m_Tokens.empty())
        {
            m_Layout->m_Tokens.pop_back();
        }
        size_t annotationStart = t.m_Span.m_Start;
        const auto k_Hint = ParseClosureInlineHint(annotationStart);
        if (m_Stopped || !k_Hint)
        {
            return {};
        }
        if (At("fn"))
        {
            const auto k_FnTok = Take();
            left = ParseClosureLiteral(k_FnTok, /*asyncClosure=*/false, annotationStart, *k_Hint);
        }
        else if (AsyncClosureFollows())
        {
            const auto k_AsyncTok = Take();
            left = ParseAsyncClosure(k_AsyncTok, *k_Hint, annotationStart);
        }
        else if (m_LanguageMode == LanguageMode::Beta2026 && !m_DisallowShorthandClosure)
        {
            const auto k_Peeked = Take();
            const auto k_Shorthand = ShorthandClosureKind(k_Peeked);
            if (k_Shorthand == ShorthandClosureForm::InvalidHeader)
            {
                Fail("E0003", "shorthand closures do not accept parameter types or modifiers; use 'fn(...)'",
                     k_Peeked.m_Span);
                return {};
            }
            if (k_Shorthand != ShorthandClosureForm::None)
            {
                left = ParseShorthandClosure(k_Peeked, k_Shorthand == ShorthandClosureForm::Parenthesized, *k_Hint,
                                             annotationStart);
            }
            else
            {
                Fail("E0122", "@codegen::inline / @codegen::noinline attach to fn declarations and closure expressions",
                     {annotationStart, k_Peeked.m_Span.m_End});
                return {};
            }
        }
        else
        {
            Fail("E0122", "@codegen::inline / @codegen::noinline attach to fn declarations and closure expressions",
                 {annotationStart, Peek().m_Span.m_End});
            return {};
        }
        if (m_Stopped)
        {
            return {};
        }
        if (lowest <= 13 && At("("))
        {
            Fail("E0003", "parenthesize a closure literal before calling it", Peek().m_Span);
            return {};
        }
        return left;
    }
    if (t.m_Text == "if")
    {
        left = ParseIfExpression(t); // D1107
    }
    else if (t.m_Text == "match")
    {
        left = MakeExpr();
        left->m_Kind = Expr::Kind::Match;
        auto scrut = ParseExpression(1, false);
        if (m_Stopped)
        {
            return {};
        }
        left->m_Args.push_back(std::move(scrut));
        const auto k_Lbrace = Need("{");
        if (m_Stopped)
        {
            return {};
        }
        Mark(k_Lbrace, SyntaxLayout::Role::Match);
        while (!At("}") && Peek().m_Kind != Token::Kind::End)
        {
            auto arm = MakeMatchArm();
            arm->m_Span.m_Start = Peek().m_Span.m_Start;
            if (AtCondition())
            { // H5.4b gated arm
                arm->m_TargetConditions = GatedPart("match arm");
                if (m_Stopped)
                {
                    return {};
                }
            }
            ParseMatchPattern(*arm);
            if (m_Stopped)
            {
                return {};
            }
            // R8 carry: arm bindings are locals for closure capture lists (guard +
            // body).
            const size_t k_OuterLocals = m_LocalNames.size();
            m_LocalNames.insert(m_LocalNames.end(), arm->m_Bindings.begin(), arm->m_Bindings.end());
            if (Eat("if"))
            { // L8 (D649) guard
                const ShorthandClosureScope k_GuardScope(*this, true);
                arm->m_Guard = ParseExpression(1, false);
                if (m_Stopped)
                {
                    m_LocalNames.resize(k_OuterLocals);
                    return {};
                }
            }
            Need("=>");
            if (m_Stopped)
            {
                m_LocalNames.resize(k_OuterLocals);
                return {};
            }
            {
                const ShorthandClosureScope k_BodyScope(*this, false);
                if (At("{"))
                {
                    arm->m_Body = ParseBlock();
                    Eat(",");
                }
                else
                {
                    arm->m_Expr = ParseExpression();
                    Need(",");
                }
            }
            m_LocalNames.resize(k_OuterLocals);
            if (m_Stopped)
            {
                return {};
            }
            arm->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
            if (!arm->m_TargetConditions.empty())
            {
                m_ConditionBlocks.push_back({{}, nullptr, left.Get(), arm.Get(), arm->m_Span.m_Start});
            }
            left->m_Arms.push_back(std::move(arm));
        }
        Need("}");
    }
    else if (t.m_Text == "@")
    {
        left = ParseEmbedding(t);
    }
    else if (t.m_Text == "try")
    {
        left = MakeExpr();
        left->m_Kind = Expr::Kind::Try;
        left->m_Args.push_back(ParseExpression(k_PrefixOperand, namedInitializer));
    }
    else if (t.m_Text == "await")
    {
        // R9 step 3: `try await f()` = `try (await f())` (spec 20).
        left = MakeExpr();
        left->m_Kind = Expr::Kind::Await;
        left->m_Args.push_back(ParseExpression(k_PrefixOperand, namedInitializer));
    }
    else if (t.m_Text == ".")
    {
        Mark(t, SyntaxLayout::Role::Prefix);
        left = MakeExpr();
        left->m_Kind = Expr::Kind::Variant;
        const bool k_ContextualNew = m_LanguageMode == LanguageMode::Beta2026 && Peek().m_Text == "new" &&
                                     m_Position + 1 < m_Tokens.size() &&
                                     (m_Tokens[m_Position + 1].m_Text == "(" || m_Tokens[m_Position + 1].m_Text == "<");
        const auto k_Name = k_ContextualNew ? MemberName() : ParseIdentifier();
        left->m_Text = '.' + k_Name.m_Text;
        if (!m_Stopped && m_LanguageMode == LanguageMode::Beta2026)
        {
            if (TypeArgumentsFollow())
            {
                left->m_TypeArgs = ParseTypeArguments();
                if (m_Stopped)
                {
                    return {};
                }
                if (!At("("))
                {
                    Fail("E0003", "contextual type-level member with type arguments must be called with '(...)'",
                         Peek().m_Span);
                    return {};
                }
            }
            if (At("("))
            {
                left->m_Kind = Expr::Kind::Call;
                left->m_ContextualCall = true;
                Mark(Take(), SyntaxLayout::Role::List);
                const ShorthandClosureScope k_ArgsScope(*this, false);
                if (!At(")"))
                {
                    do
                    {
                        k_CheckNoNamedArg();
                        if (m_Stopped)
                        {
                            return {};
                        }
                        left->m_Args.push_back(ParseExpression());
                        if (m_Stopped)
                        {
                            return {};
                        }
                    } while (Eat(",") && !At(")"));
                }
                Need(")");
                if (m_Stopped)
                {
                    return {};
                }
            }
            else if (namedInitializer && Eat("{"))
            {
                ParseInitializer(*left);
                left->m_Kind = Expr::Kind::Variant;
            }
            if (!m_Stopped && k_ContextualNew && !left->m_ContextualCall)
            {
                Fail("E0003", "contextual '.new' must be called with '(...)'", k_Name.m_Span);
                return {};
            }
        }
        else if (!m_Stopped && namedInitializer && Eat("{"))
        {
            ParseInitializer(*left);
            left->m_Kind = Expr::Kind::Variant;
        }
    }
    else if (t.m_Text == "new")
    {
        left = MakeExpr();
        left->m_Kind = Expr::Kind::New;
        if (At("@") && !IsAtImportCAt(m_Position))
        {
            size_t annotationStart = Peek().m_Span.m_Start;
            const auto k_Hint = ParseClosureInlineHint(annotationStart);
            if (m_Stopped || !k_Hint)
            {
                return {};
            }
            E closure;
            if (At("fn"))
            {
                const auto k_FnTok = Take();
                closure = ParseClosureLiteral(k_FnTok, /*asyncClosure=*/false, annotationStart, *k_Hint);
            }
            else if (AsyncClosureFollows())
            {
                const auto k_AsyncTok = Take();
                closure = ParseAsyncClosure(k_AsyncTok, *k_Hint, annotationStart);
            }
            else
            {
                Fail("E0122", "@codegen::inline / @codegen::noinline attach to fn declarations and closure expressions",
                     {annotationStart, Peek().m_Span.m_End});
                return {};
            }
            if (m_Stopped)
            {
                return {};
            }
            left->m_Args.push_back(std::move(closure));
            left->m_Span = {t.m_Span.m_Start, left->m_Args[0]->m_Span.m_End};
            return left;
        }
        if (At("fn"))
        {
            // R4d d4 slice 3 (D753): `new fn [move x](..) { .. }` boxes the closure's
            // env; the checker coerces the `own Env` to `own Fn(..)`.
            const auto k_Keyword = Take();
            auto closure = ParseClosureLiteral(k_Keyword);
            if (m_Stopped)
            {
                return {};
            }
            left->m_Args.push_back(std::move(closure));
            left->m_Span = {t.m_Span.m_Start, left->m_Args[0]->m_Span.m_End};
            return left;
        }
        if (AsyncClosureFollows())
        {
            auto closure = ParseAsyncClosure(Take());
            if (m_Stopped)
            {
                return {};
            }
            left->m_Args.push_back(std::move(closure));
            left->m_Span = {t.m_Span.m_Start, left->m_Args[0]->m_Span.m_End};
            return left;
        }
        auto value = MakeExpr();
        value->m_Text = ParsePath(&value->m_ModuleSegments);
        if (m_Stopped)
        {
            return {};
        }
        value->m_Span.m_Start = t.m_Span.m_Start;
        if (At("<"))
        {
            value->m_TypeArgs = ParseTypeArguments();
            if (m_Stopped)
            {
                return {};
            }
        }
        Need("{");
        if (m_Stopped)
        {
            return {};
        }
        ParseInitializer(*value);
        if (m_Stopped)
        {
            return {};
        }
        left->m_Args.push_back(std::move(value));
    }
    else if (t.m_Text == "&" && RawAddressFollows())
    {
        // `&raw place` / `&raw mut place` (D595: `raw` is contextual right after
        // `&`).
        Mark(t, SyntaxLayout::Role::Prefix);
        Take();
        left = MakeExpr();
        left->m_Kind = Expr::Kind::RawAddress;
        left->m_Text = Eat("mut") ? "&raw mut" : "&raw";
        left->m_Args.push_back(ParseExpression(k_PrefixOperand, namedInitializer));
    }
    else if (t.m_Text == "&" || t.m_Text == "*" || t.m_Text == "move")
    {
        if (t.m_Text != "move")
        {
            Mark(t, SyntaxLayout::Role::Prefix);
        }
        left = MakeExpr();
        left->m_Kind = t.m_Text == "&"   ? Expr::Kind::Borrow
                       : t.m_Text == "*" ? Expr::Kind::Dereference
                                         : Expr::Kind::Move;
        left->m_Text = t.m_Text == "&" && Eat("mut") ? "&mut" : t.m_Text;
        left->m_Args.push_back(ParseExpression(k_PrefixOperand, namedInitializer));
    }
    else if (t.m_Text == "-" || t.m_Text == "-%" || t.m_Text == "+" || t.m_Text == "!" || t.m_Text == "~")
    {
        Mark(t, SyntaxLayout::Role::Prefix);
        left = MakeExpr();
        left->m_Kind = Expr::Kind::Unary;
        left->m_Text = t.m_Text;
        left->m_Args.push_back(ParseExpression(k_PrefixOperand, namedInitializer));
    }
    else if (t.m_Text == "(")
    {
        const ShorthandClosureScope k_ParenScope(*this, false);
        if (At(")"))
        {
            Fail("E0003", "empty tuple literal '()' does not exist", Peek().m_Span);
            return {};
        }
        const auto k_CheckNamed = [&]
        {
            if (Peek().m_Kind == Token::Kind::Word && m_Position + 1 < m_Tokens.size() &&
                m_Tokens[m_Position + 1].m_Text == ":")
            {
                FailNote("E0003", "tuple elements cannot be named", m_Tokens[m_Position + 1].m_Span,
                         "use a struct for named fields");
            }
        };
        k_CheckNamed();
        if (m_Stopped)
        {
            return {};
        }
        auto first = ParseExpression();
        if (m_Stopped)
        {
            return {};
        }
        if (Eat(","))
        {
            if (At(")"))
            {
                Fail("E0003", "tuples require at least 2 elements (no 1-tuples)", Peek().m_Span);
                return {};
            }
            Mark(t, SyntaxLayout::Role::List);
            left = MakeExpr();
            left->m_Kind = Expr::Kind::Initializer;
            left->m_Text = "$tuple";
            left->m_Args.push_back(std::move(first));
            while (!At(")"))
            {
                k_CheckNamed();
                if (m_Stopped)
                {
                    return {};
                }
                left->m_Args.push_back(ParseExpression());
                if (m_Stopped)
                {
                    return {};
                }
                if (!Eat(","))
                {
                    break;
                }
            }
            Need(")");
            if (m_Stopped)
            {
                return {};
            }
            left->m_FieldNames.reserve(left->m_Args.size());
            for (size_t i = 0; i < left->m_Args.size(); ++i)
            {
                left->m_FieldNames.push_back(std::to_string(i));
            }
        }
        else
        {
            Need(")");
            if (m_Stopped)
            {
                return {};
            }
            left = std::move(first);
            left->m_Parenthesized = true;
        }
    }
    else if (t.m_Text == "[")
    {
        const ShorthandClosureScope k_BracketScope(*this, false);
        Mark(t, SyntaxLayout::Role::List);
        left = MakeExpr();
        left->m_Kind = Expr::Kind::ArrayLiteral;
        if (!At("]"))
        {
            left->m_Args.push_back(ParseExpression());
            if (m_Stopped)
            {
                return {};
            }
            if (Eat(";"))
            {
                left->m_Kind = Expr::Kind::ArrayRepeat;
                const AstArenaPauseGuard k_Pause;
                left->m_Count = ToSharedExpr(ParseExpression());
            }
            else
            {
                while (Eat(",") && !At("]"))
                {
                    left->m_Args.push_back(ParseExpression());
                    if (m_Stopped)
                    {
                        return {};
                    }
                }
            }
        }
        Need("]");
    }
    else if (t.m_Kind == Token::Kind::Text && t.m_Text.front() == '$')
    {
        left = ParseInterpolated(t);
    }
    else
    {
        left = MakeExpr();
        left->m_Text = t.m_Text;
        if (t.m_Text == "{")
        {
            left->m_Text.clear();
            ParseInitializer(*left);
        }
        else if (t.m_Kind == Token::Kind::Number)
        {
            left->m_Kind = Expr::Kind::Integer;
        }
        else if (t.m_Kind == Token::Kind::Char)
        {
            left->m_Kind = Expr::Kind::Integer;
            left->m_Literal = t.m_Text.front() == 'b' ? Expr::Literal::Byte : Expr::Literal::Char;
            size_t at = t.m_Span.m_Start;
            uint32_t ch = 0;
            if (!TryScanCharLiteral(m_Source, at, ch))
            {
                m_Stopped = true;
                return {};
            }
            left->m_Text = std::to_string(ch);
        }
        else if (t.m_Kind == Token::Kind::Text && (t.m_Text.front() == 'c' || t.m_Text.front() == 'w'))
        {
            // R6a.9f: a C string literal (static CStr / WStr, NUL appended in
            // lowering).
            left->m_Kind = Expr::Kind::Integer;
            left->m_Literal = t.m_Text.front() == 'c' ? Expr::Literal::CText : Expr::Literal::WText;
            m_CTextLiterals = true;
            if (!TryDecodeCText(m_Source, t, left->m_Text))
            {
                m_Stopped = true;
                return {};
            }
        }
        else if (t.m_Kind == Token::Kind::Text && t.m_Text.front() == 'b')
        {
            // R6a.9g: a byte string literal, a static `Slice<u8>` like
            // `@build::embed`.
            left->m_Kind = Expr::Kind::Integer;
            left->m_Literal = Expr::Literal::Bytes;
            if (!TryDecodeByteText(m_Source, t, left->m_Text))
            {
                m_Stopped = true;
                return {};
            }
        }
        else if (t.m_Kind == Token::Kind::Text)
        {
            // A string literal: a static StringView over its decoded UTF-8 bytes (R2
            // step 3). An Integer node like char literals, so borrow analysis sees a
            // constant.
            left->m_Kind = Expr::Kind::Integer;
            left->m_Literal = Expr::Literal::Text;
            m_TextLiterals = true;
            if (!TryDecodeText(m_Source, t, left->m_Text))
            {
                m_Stopped = true;
                return {};
            }
        }
        else if (t.m_Kind == Token::Kind::FloatNumber)
        {
            left->m_Kind = Expr::Kind::Float;
        }
        else if (t.m_Text == "true" || t.m_Text == "false")
        {
            left->m_Kind = Expr::Kind::Boolean;
        }
        else if (t.m_Text == "null")
        {
            left->m_Kind = Expr::Kind::Null;
        }
        else if (t.m_Text == "try")
        {
            Fail("E0901", "expression feature '" + t.m_Text + "' is not implemented", t.m_Span);
            return {};
        }
        else if (t.m_Kind == Token::Kind::Word)
        {
            ValidateIdentifier(t);
            if (m_Stopped)
            {
                return {};
            }
            left->m_Kind = Expr::Kind::Name;
            while (Eat("::"))
            {
                const bool k_AllowNew = m_LanguageMode == LanguageMode::Beta2026 &&
                                        !(Peek().m_Text == "new" && m_Position + 1 < m_Tokens.size() &&
                                          m_Tokens[m_Position + 1].m_Text == "::");
                left->m_Text += '.' + (k_AllowNew ? MemberName() : ParseIdentifier()).m_Text;
                if (m_Stopped)
                {
                    return {};
                }
                ++left->m_ModuleSegments;
                if (m_LanguageMode == LanguageMode::Beta2026)
                {
                    left->m_TypeLevelPath = true;
                }
            }
            if (TypeArgumentsFollow())
            {
                left->m_TypeArgs = ParseTypeArguments();
            }
        }
        else if (t.m_Text == "|" || t.m_Text == "||")
        {
            FailNote("E0003", "expected expression", t.m_Span,
                     "a closure is `fn(x: i32): i32 => x + 1` (no `|x|` syntax)");
            return {};
        }
        else
        {
            Fail("E0003", "expected expression", t.m_Span);
            return {};
        }
    }
    if (m_Stopped)
    {
        return {};
    }
    left->m_Span = {t.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
    TreeLimit(*left);
    if (m_Stopped)
    {
        return {};
    }
    if (statementMatch && left->m_Kind == Expr::Kind::Match &&
        std::any_of(left->m_Arms.begin(), left->m_Arms.end(),
                    [](const auto& arm)
                    {
                        return static_cast<bool>(arm->m_Body);
                    }))
    {
        return left;
    }
    bool sawDot = false;
    while (true)
    {
        if (At("::"))
        {
            if (m_LanguageMode == LanguageMode::Beta2026 && left->m_Kind == Expr::Kind::Name && !sawDot &&
                !left->m_Parenthesized)
            {
                Take();
                left->m_TypeLevelPath = true;
                ++left->m_ModuleSegments;
                const bool k_AllowNew = !(Peek().m_Text == "new" && m_Position + 1 < m_Tokens.size() &&
                                          m_Tokens[m_Position + 1].m_Text == "::");
                const auto k_Mname = k_AllowNew ? MemberName() : ParseIdentifier();
                if (m_Stopped)
                {
                    return {};
                }
                left->m_Text += '.' + k_Mname.m_Text;
                left->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
                ++left->m_TreeDepth;
                if (left->m_TreeDepth > k_Limits.m_Expression)
                {
                    Fail("E0002",
                         "expression tree depth exceeds the compiler's stack-derived limit "
                         "of " +
                             std::to_string(k_Limits.m_Expression),
                         left->m_Span);
                    return {};
                }
                if (TypeArgumentsFollow())
                {
                    auto nextArgs = ParseTypeArguments();
                    if (m_Stopped)
                    {
                        return {};
                    }
                    if (left->m_TypeArgs)
                    {
                        if (!left->m_OwnerTypeArgs)
                        {
                            left->m_OwnerTypeArgs = std::move(left->m_TypeArgs);
                        }
                        else
                        {
                            Fail("E0003", "unexpected extra type argument list in path",
                                 m_Tokens[m_Position - 1].m_Span);
                            return {};
                        }
                    }
                    left->m_TypeArgs = std::move(nextArgs);
                    left->m_TypeArgsOnType = false;
                    left->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
                }
                else if (left->m_TypeArgs)
                {
                    left->m_TypeArgsOnType = true;
                }
                continue;
            }
            Fail("E0003", "'::' qualifies modules; use '.' for type/value members", Peek().m_Span);
            return {};
        }
        if (namedInitializer && At("{") && left->m_Kind == Expr::Kind::Name && lowest <= 13)
        {
            Take();
            ParseInitializer(*left);
            if (m_Stopped)
            {
                return {};
            }
            continue;
        }
        if (At("(") && lowest <= 13)
        {
            if (left->m_Kind == Expr::Kind::Variant)
            {
                Fail("E0102", "an enum variant is not callable", left->m_Span);
                return {};
            }
            if ((left->m_Kind != Expr::Kind::Name && left->m_Kind != Expr::Kind::Member) || left->m_Parenthesized)
            {
                // R4d d2: a call through a function pointer value (`(s.f)(x)`,
                // `a[i](x)`): a Call with empty text, args[0] = the callee.
                auto callee = std::move(left);
                left = MakeExpr();
                left->m_Kind = Expr::Kind::Call;
                left->m_Span = callee->m_Span;
                left->m_Args.push_back(std::move(callee));
                Mark(Take(), SyntaxLayout::Role::List);
                const ShorthandClosureScope k_ArgsScope(*this, false);
                if (!At(")"))
                {
                    do
                    {
                        k_CheckNoNamedArg();
                        if (m_Stopped)
                        {
                            return {};
                        }
                        left->m_Args.push_back(ParseExpression());
                        if (m_Stopped)
                        {
                            return {};
                        }
                    } while (Eat(",") && !At(")"));
                }
                const auto k_Rparen = Need(")");
                if (m_Stopped)
                {
                    return {};
                }
                left->m_Span.m_End = k_Rparen.m_Span.m_End;
                TreeLimit(*left);
                if (m_Stopped)
                {
                    return {};
                }
                continue;
            }
            Mark(Take(), SyntaxLayout::Role::List);
            left->m_Kind = left->m_Kind == Expr::Kind::Member ? Expr::Kind::MethodCall : Expr::Kind::Call;
            if (left->m_Kind == Expr::Kind::Call &&
                (left->m_Text == "size_of" || left->m_Text == "align_of" || left->m_Text == "offset_of"))
            {
                m_LayoutQueryUsed = true;
            }
            const ShorthandClosureScope k_ArgsScope(*this, false);
            if (!At(")"))
            {
                do
                {
                    k_CheckNoNamedArg();
                    if (m_Stopped)
                    {
                        return {};
                    }
                    left->m_Args.push_back(ParseExpression());
                    if (m_Stopped)
                    {
                        return {};
                    }
                } while (Eat(",") && !At(")"));
            }
            const auto k_Rparen = Need(")");
            if (m_Stopped)
            {
                return {};
            }
            left->m_Span.m_End = k_Rparen.m_Span.m_End;
            TreeLimit(*left);
            if (m_Stopped)
            {
                return {};
            }
            continue;
        }
        if (At("as") && lowest <= 12)
        {
            Take();
            auto cast = MakeExpr();
            cast->m_Kind = Expr::Kind::Cast;
            cast->m_Span.m_Start = left->m_Span.m_Start;
            // D591: no pointer suffix after `as` (no cast makes a pointer), so
            // `x as u64 * 2` stays a multiplication.
            {
                // Restored on a failed type too, so later `T*` still parse as pointers.
                const CastTypeScope k_Scope(*this, true);
                cast->m_CastType = ParseType();
            }
            if (m_Stopped)
            {
                return {};
            }
            cast->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
            cast->m_Args.push_back(std::move(left));
            TreeLimit(*cast);
            if (m_Stopped)
            {
                return {};
            }
            left = std::move(cast);
            continue;
        }
        if (At(".") && lowest <= 13 && m_Position + 1 < m_Tokens.size() &&
            (m_Tokens[m_Position + 1].m_Kind == Token::Kind::Number ||
             m_Tokens[m_Position + 1].m_Kind == Token::Kind::FloatNumber))
        {
            const auto k_PureDigits = [](std::string_view text)
            {
                return !text.empty() && std::all_of(text.begin(), text.end(), Digit);
            };
            Take();
            const auto k_Tok = Take();
            if (k_Tok.m_Kind == Token::Kind::Number)
            {
                if (!k_PureDigits(k_Tok.m_Text))
                {
                    Fail("E0003", "tuple element index must be a decimal integer", k_Tok.m_Span);
                    return {};
                }
                auto member = MakeExpr();
                member->m_Kind = Expr::Kind::Member;
                member->m_Text = k_Tok.m_Text;
                member->m_Span = {left->m_Span.m_Start, k_Tok.m_Span.m_End};
                member->m_Args.push_back(std::move(left));
                TreeLimit(*member);
                if (m_Stopped)
                {
                    return {};
                }
                left = std::move(member);
                continue;
            }
            const auto k_Dot = k_Tok.m_Text.find('.');
            const auto k_First = k_Dot == std::string::npos ? std::string() : k_Tok.m_Text.substr(0, k_Dot);
            const auto k_Second = k_Dot == std::string::npos ? std::string() : k_Tok.m_Text.substr(k_Dot + 1);
            const bool k_SecondIdent = ValidIdentifier(k_Second) || k_Second == "new";
            if (k_Dot == std::string::npos || !k_PureDigits(k_First) || (!k_PureDigits(k_Second) && !k_SecondIdent))
            {
                Fail("E0003", "invalid member access after '.'", k_Tok.m_Span);
                return {};
            }
            auto outer = MakeExpr();
            outer->m_Kind = Expr::Kind::Member;
            outer->m_Text = k_First;
            outer->m_Span = {left->m_Span.m_Start, k_Tok.m_Span.m_Start + k_Dot};
            outer->m_Args.push_back(std::move(left));
            TreeLimit(*outer);
            if (m_Stopped)
            {
                return {};
            }
            auto inner = MakeExpr();
            inner->m_Kind = Expr::Kind::Member;
            inner->m_Text = k_Second;
            if (k_SecondIdent && TypeArgumentsFollow())
            {
                inner->m_TypeArgs = ParseTypeArguments();
                if (m_Stopped)
                {
                    return {};
                }
            }
            inner->m_Span = {outer->m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
            inner->m_Args.push_back(std::move(outer));
            TreeLimit(*inner);
            if (m_Stopped)
            {
                return {};
            }
            left = std::move(inner);
            continue;
        }
        if (At(".") && left->m_Kind == Expr::Kind::Name)
        {
            Take();
            sawDot = true;
            left->m_TypeArgsOnType = left->m_TypeArgsOnType || left->m_TypeArgs != nullptr;
            const auto k_Mname = MemberName();
            if (m_Stopped)
            {
                return {};
            }
            left->m_Text += '.' + k_Mname.m_Text;
            left->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
            // The checker expands a local-rooted dotted name into one Member node per
            // segment, and every later pass recurses through that chain: charge it as
            // expression depth here, before any tree is built.
            ++left->m_TreeDepth;
            if (left->m_TreeDepth > k_Limits.m_Expression)
            {
                Fail("E0002",
                     "expression tree depth exceeds the compiler's stack-derived limit "
                     "of " +
                         std::to_string(k_Limits.m_Expression),
                     left->m_Span);
                return {};
            }
            // `S.m<T>(..)` / `value.m<T>(..)` (D468): a generic method's explicit
            // args. `Type<T>.m` keeps its args on the type.
            if (!left->m_TypeArgs && TypeArgumentsFollow())
            {
                left->m_TypeArgs = ParseTypeArguments();
                if (m_Stopped)
                {
                    return {};
                }
                left->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
            }
            continue;
        }
        if (At(".") && lowest <= 13)
        {
            Take();
            auto member = MakeExpr();
            member->m_Kind = Expr::Kind::Member;
            const auto k_Mname = MemberName();
            if (m_Stopped)
            {
                return {};
            }
            member->m_Text = k_Mname.m_Text;
            // `p.f().cast<u8>()`: a generic method's explicit args after a call
            // result (H2.2a debt), same rule as the dotted-name path above.
            if (TypeArgumentsFollow())
            {
                member->m_TypeArgs = ParseTypeArguments();
                if (m_Stopped)
                {
                    return {};
                }
            }
            member->m_Span = {left->m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
            member->m_Args.push_back(std::move(left));
            TreeLimit(*member);
            if (m_Stopped)
            {
                return {};
            }
            left = std::move(member);
            continue;
        }
        if (At("[") && lowest <= 13)
        {
            const ShorthandClosureScope k_IndexScope(*this, false);
            Mark(Take(), SyntaxLayout::Role::Tight);
            auto index = MakeExpr();
            index->m_Kind = Expr::Kind::Index;
            index->m_Args.push_back(std::move(left));
            // L1 (D632): `xs[a..b]` / `[a..=b]` / `[..b]` / `[a..]` / `[..]` is a
            // view of the source (args = base, start [, end]; no end = to the
            // length).
            if (At("..") || At("..="))
            {
                index->m_Args.push_back(Synthetic(Expr::Kind::Integer, "0", Peek().m_Span));
            }
            else
            {
                auto startExpr = ParseExpression();
                if (m_Stopped)
                {
                    return {};
                }
                index->m_Args.push_back(std::move(startExpr));
            }
            if (At("..") || At("..="))
            {
                index->m_RangeIndex = true;
                const auto k_Dots = Take();
                if (!At("]"))
                {
                    auto end = ParseExpression();
                    if (m_Stopped)
                    {
                        return {};
                    }
                    if (k_Dots.m_Text == "..=")
                    {
                        auto bump = Synthetic(Expr::Kind::Binary, "+", end->m_Span);
                        bump->m_Args.push_back(std::move(end));
                        bump->m_Args.push_back(Synthetic(Expr::Kind::Integer, "1", k_Dots.m_Span));
                        end = std::move(bump);
                    }
                    index->m_Args.push_back(std::move(end));
                }
                else if (k_Dots.m_Text == "..=")
                {
                    Fail("E0003", "an inclusive range `..=` needs an end", k_Dots.m_Span);
                    return {};
                }
            }
            const auto k_Rbracket = Need("]");
            if (m_Stopped)
            {
                return {};
            }
            index->m_Span = {index->m_Args[0]->m_Span.m_Start, k_Rbracket.m_Span.m_End};
            TreeLimit(*index);
            if (m_Stopped)
            {
                return {};
            }
            left = std::move(index);
            continue;
        }
        const int k_P = Precedence(Peek().m_Text);
        if (k_P < lowest || k_P == 0)
        {
            break;
        }
        if (GuardExitFollows())
        {
            if (allowGuardExit)
            {
                break;
            }
            Take();
            const auto k_ExitTok = Take();
            Fail("E0003", "an exit after '?\?' must finish a local binding", k_ExitTok.m_Span);
            return {};
        }
        const auto k_Op = Take();
        auto right = ParseExpression(k_Op.m_Text == "??" ? k_P : k_P + 1, namedInitializer);
        if (m_Stopped)
        {
            return {};
        }
        const bool k_Comparison = k_P == 7 || k_P == 8;
        if (k_Comparison && !left->m_Parenthesized && left->m_Kind == Expr::Kind::Binary &&
            (Precedence(left->m_Text) == 7 || Precedence(left->m_Text) == 8))
        {
            Fail("E0004", "chained comparisons require explicit boolean operations", k_Op.m_Span);
            return {};
        }
        auto binary = MakeExpr();
        binary->m_Kind = Expr::Kind::Binary;
        binary->m_Text = k_Op.m_Text;
        binary->m_Span = {left->m_Span.m_Start, right->m_Span.m_End};
        binary->m_Args.push_back(std::move(left));
        binary->m_Args.push_back(std::move(right));
        TreeLimit(*binary);
        if (m_Stopped)
        {
            return {};
        }
        left = std::move(binary);
    }
    return left;
}

} // namespace Agni::SyntaxInternal
