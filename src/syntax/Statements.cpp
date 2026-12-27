#include <algorithm>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "language/LangItems.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Parser.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::ForInPatternFollows() const -> bool
{
    if (m_Position >= m_Tokens.size())
    {
        return false;
    }
    if (m_Tokens[m_Position].m_Kind == Token::Kind::Word && m_Position + 1 < m_Tokens.size() &&
        (m_Tokens[m_Position + 1].m_Text == "in" || m_Tokens[m_Position + 1].m_Text == ","))
    {
        return true;
    }
    if (m_Tokens[m_Position].m_Text != "(" && m_Tokens[m_Position].m_Text != "{" && !TypedStructPatternFollows())
    {
        return false;
    }
    size_t i = m_Position;
    int paren = 0;
    int brace = 0;
    int angle = 0;
    bool sawDelim = false;
    while (i < m_Tokens.size())
    {
        const auto& txt = m_Tokens[i].m_Text;
        if (txt == ";" || m_Tokens[i].m_Kind == Token::Kind::End)
        {
            return false;
        }
        if (txt == "(")
        {
            ++paren;
            sawDelim = true;
        }
        else if (txt == ")")
        {
            if (paren == 0)
            {
                return false;
            }
            --paren;
        }
        else if (txt == "{")
        {
            ++brace;
            sawDelim = true;
        }
        else if (txt == "}")
        {
            if (brace == 0)
            {
                return false;
            }
            --brace;
        }
        else if (txt == "<")
        {
            ++angle;
        }
        else if (txt == ">" && angle > 0)
        {
            --angle;
        }
        ++i;
        if (sawDelim && paren == 0 && brace == 0 && angle == 0)
        {
            return i < m_Tokens.size() && m_Tokens[i].m_Text == "in";
        }
    }
    return false;
}

auto Parser::ParseRangeFor(S loop) -> S
{
    BindingPattern pattern;
    if (At("(") || At("{") || TypedStructPatternFollows())
    {
        pattern = ParseBindingPattern(false);
        if (m_Stopped)
        {
            return {};
        }
    }
    else
    {
        const auto k_Name = ParseIdentifier();
        if (m_Stopped)
        {
            return {};
        }
        if (At(","))
        {
            FailNote("E0003", "a `for` binds one pattern", Peek().m_Span,
                     "index and element: `for ((i, x) in xs.enumerate())`");
            return {};
        }
        pattern.m_Kind = BindingPattern::Kind::Name;
        pattern.m_Name = k_Name.m_Text;
        pattern.m_Span = k_Name.m_Span;
    }
    Need("in");
    const auto k_Tag = std::to_string(++m_HiddenLoops);
    auto first = ParseExpression();
    if (m_Stopped)
    {
        return {};
    }
    const bool k_Range = At("..") || At("..=");
    const bool k_Inclusive = k_Range && Peek().m_Text == "..=";
    E last;
    if (k_Range)
    {
        Take();
        last = ParseExpression();
        if (m_Stopped)
        {
            return {};
        }
    }
    const bool k_IsMethodEnum = !k_Range && first->m_Kind == Expr::Kind::MethodCall && first->m_Text == "enumerate" &&
                                first->m_Args.size() == 1 && !first->m_TypeArgs;
    const bool k_IsCallEnum = !k_Range && first->m_Kind == Expr::Kind::Call && first->m_Args.empty() &&
                              !first->m_TypeArgs && first->m_Text.ends_with(".enumerate") &&
                              first->m_Text.size() > std::string_view(".enumerate").size();
    const bool k_IsEnumerate = k_IsMethodEnum || k_IsCallEnum;
    if (k_IsMethodEnum)
    {
        first = std::move(first->m_Args[0]);
        if (first->m_Kind == Expr::Kind::Borrow)
        {
            first->m_Parenthesized = false;
        }
    }
    else if (k_IsCallEnum)
    {
        const size_t k_Cut = first->m_Text.size() - std::string_view(".enumerate").size();
        auto base = Synthetic(Expr::Kind::Name, first->m_Text.substr(0, k_Cut), first->m_Span);
        base->m_ModuleSegments = first->m_ModuleSegments;
        first = std::move(base);
    }
    const Span k_Head{first->m_Span.m_Start, Peek().m_Span.m_Start};
    Need(")");
    if (m_Stopped)
    {
        return {};
    }
    const size_t k_SavedLocals = m_LocalNames.size();
    CollectBindingNames(pattern, m_LocalNames);
    auto user = ParseBlock();
    m_LocalNames.resize(k_SavedLocals);
    if (m_Stopped)
    {
        return {};
    }
    auto wrapper = MakeStmt();
    wrapper->m_Kind = Stmt::Kind::Block;
    wrapper->m_RangeFor = k_Range;
    wrapper->m_ForEnumerate = k_IsEnumerate;
    wrapper->m_Span = {loop->m_Span.m_Start, user->m_Span.m_End};
    const auto k_Index = "$i" + k_Tag;
    E elemInit;
    if (k_Range)
    {
        const auto k_End = "$end" + k_Tag;
        const bool k_EndFirst = LiteralBound(*first);
        auto start = HiddenBinding(k_Index, true, std::move(first), k_Head);
        auto stop = HiddenBinding(k_End, false, std::move(last), k_Head);
        if (k_EndFirst)
        {
            wrapper->m_Statements.push_back(std::move(stop));
            wrapper->m_Statements.push_back(std::move(start));
        }
        else
        {
            wrapper->m_Statements.push_back(std::move(start));
            wrapper->m_Statements.push_back(std::move(stop));
        }
        auto compare = Synthetic(Expr::Kind::Binary, k_Inclusive ? "<=" : "<", k_Head);
        compare->m_Args.push_back(Synthetic(Expr::Kind::Name, k_Index, k_Head));
        compare->m_Args.push_back(Synthetic(Expr::Kind::Name, k_End, k_Head));
        loop->m_Condition = std::move(compare);
        elemInit = Synthetic(Expr::Kind::Name, k_Index, pattern.m_Span);
    }
    else
    {
        const auto k_View = "$s" + k_Tag;
        // L1 slice 2 (D630): `for (x in &mut xs)` binds `x: &mut T` through an
        // exclusive view. The checker (`for_in_form`) turns the Block into the
        // Iterator protocol form when the iterable is not an array / view (D631,
        // D-C265).
        wrapper->m_ForIn = true;
        const bool k_Exclusive =
            first->m_Kind == Expr::Kind::Borrow && first->m_Text == "&mut" && !first->m_Parenthesized;
        if (k_Exclusive)
        {
            first = std::move(first->m_Args[0]);
        }
        wrapper->m_ForExclusive = k_Exclusive;
        // A value that is not a place (`for (x in mk())`) is bound first: a view
        // cannot borrow a temporary. `&mut mk()` binds a `var`: the exclusive
        // borrow needs a mutable place.
        if (first->m_Kind == Expr::Kind::Call || first->m_Kind == Expr::Kind::MethodCall ||
            first->m_Kind == Expr::Kind::ArrayLiteral || first->m_Kind == Expr::Kind::ArrayRepeat ||
            first->m_Kind == Expr::Kind::Try || first->m_Kind == Expr::Kind::Match ||
            first->m_Kind == Expr::Kind::Initializer)
        {
            const auto k_Owner = "$a" + k_Tag;
            wrapper->m_Statements.push_back(HiddenBinding(k_Owner, k_Exclusive, std::move(first), k_Head));
            first = Synthetic(Expr::Kind::Name, k_Owner, k_Head);
        }
        auto all = Synthetic(Expr::Kind::Index, "", k_Head);
        all->m_RangeIndex = true;
        all->m_Args.push_back(std::move(first));
        all->m_Args.push_back(Synthetic(Expr::Kind::Integer, "0", k_Head));
        // `&xs[..]`: a shared view, so the body may still read `xs` (a `SliceMut` /
        // `&mut` operand would otherwise keep its exclusive access).
        auto shared = Synthetic(Expr::Kind::Borrow, k_Exclusive ? "&mut" : "&", k_Head);
        shared->m_Args.push_back(std::move(all));
        wrapper->m_Statements.push_back(HiddenBinding(k_View, false, std::move(shared), k_Head));
        auto start = HiddenBinding(k_Index, true, Synthetic(Expr::Kind::Integer, "0", k_Head), k_Head);
        start->m_Annotation = Type{"usize"};
        wrapper->m_Statements.push_back(std::move(start));
        auto compare = Synthetic(Expr::Kind::Binary, "<", k_Head);
        compare->m_Args.push_back(Synthetic(Expr::Kind::Name, k_Index, k_Head));
        compare->m_Args.push_back(Synthetic(Expr::Kind::Call, k_View + ".len", k_Head));
        loop->m_Condition = std::move(compare);
        auto atIndex = Synthetic(Expr::Kind::Index, "", pattern.m_Span);
        atIndex->m_Args.push_back(Synthetic(Expr::Kind::Name, k_View, pattern.m_Span));
        atIndex->m_Args.push_back(Synthetic(Expr::Kind::Name, k_Index, pattern.m_Span));
        elemInit = Synthetic(Expr::Kind::Borrow, k_Exclusive ? "&mut" : "&", pattern.m_Span);
        elemInit->m_Args.push_back(std::move(atIndex));
        if (k_IsEnumerate)
        {
            auto pair = Synthetic(Expr::Kind::Initializer, "$tuple", pattern.m_Span);
            pair->m_FieldNames = {"0", "1"};
            pair->m_Args.push_back(Synthetic(Expr::Kind::Name, k_Index, pattern.m_Span));
            pair->m_Args.push_back(std::move(elemInit));
            elemInit = std::move(pair);
        }
    }
    auto step = MakeStmt();
    step->m_Kind = Stmt::Kind::Assign;
    step->m_Op = "+=";
    step->m_Span = k_Head;
    step->m_Place = Synthetic(Expr::Kind::Name, k_Index, k_Head);
    step->m_Expr = Synthetic(Expr::Kind::Integer, "1", k_Head);
    loop->m_Increment = std::move(step);
    if (k_Inclusive)
    {
        // HX1.4 (L627): `a..=MAX` must not step past the end (`+= 1` overflowed: a
        // debug panic, an endless loop at release).
        const auto k_End = "$end" + k_Tag;
        wrapper->m_Statements.push_back(InclusiveRangeStep(
            *loop,
            [&](Span span)
            {
                return Synthetic(Expr::Kind::Name, k_Index, span);
            },
            [&](Span span)
            {
                return Synthetic(Expr::Kind::Name, k_End, span);
            },
            "$g" + k_Tag, k_Head));
    }
    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;
    body->m_Span = user->m_Span;
    if (pattern.m_Kind == BindingPattern::Kind::Name)
    {
        body->m_Statements.push_back(HiddenBinding(pattern.m_Name, pattern.m_Mut, std::move(elemInit), pattern.m_Span));
    }
    else
    {
        const auto k_Hidden = "$d" + std::to_string(++m_HiddenDestructures);
        auto headBind = HiddenBinding(k_Hidden, false, std::move(elemInit), pattern.m_Span);
        headBind->m_Destructure = BuildDestructureInfo(pattern, true);
        body->m_Statements.push_back(std::move(headBind));
        SplicePatternElements(k_Hidden, pattern, pattern.m_Span, true, body->m_Statements, false);
    }
    body->m_Statements.push_back(std::move(user));
    loop->m_Body = std::move(body);
    loop->m_Span.m_End = wrapper->m_Span.m_End;
    wrapper->m_Statements.push_back(std::move(loop));
    return wrapper;
}

auto Parser::LetNameForm() -> bool
{
    const auto& word = Peek().m_Text;
    return Peek().m_Kind == Token::Kind::Word && word != "_" && word != "ok" && word != "err" && word != "true" &&
           word != "false" && word != "null" && m_Position + 1 < m_Tokens.size() &&
           m_Tokens[m_Position + 1].m_Text == "=";
}

auto Parser::ParseWhileLet(S loop) -> S
{
    const auto k_Let = Take();
    loop->m_Condition = Synthetic(Expr::Kind::Boolean, "true", k_Let.m_Span);
    const auto k_Stop = [&](Span span)
    {
        auto brk = MakeStmt();
        brk->m_Kind = Stmt::Kind::Break;
        brk->m_Span = span;
        auto b = MakeStmt();
        b->m_Kind = Stmt::Kind::Block;
        b->m_Span = span;
        b->m_Statements.push_back(std::move(brk));
        return b;
    };
    auto inner = MakeStmt();
    inner->m_Span.m_Start = k_Let.m_Span.m_Start;
    if (LetNameForm())
    {
        inner->m_Kind = Stmt::Kind::IfLet;
        inner->m_Name = ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return {};
        }
        m_LocalNames.push_back(inner->m_Name);
        Need("=");
        inner->m_Condition = ParseExpression(1, false);
        inner->m_Body = ParseBlock();
        if (m_Stopped)
        {
            return {};
        }
        inner->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        inner->m_Otherwise = k_Stop({inner->m_Span.m_End, inner->m_Span.m_End});
    }
    else
    {
        inner = ParseIfLetPattern(std::move(inner));
        if (m_Stopped)
        {
            return {};
        }
        auto& rest = *inner->m_Expr->m_Arms[1];
        if (rest.m_Span.m_Start != rest.m_Span.m_End)
        {
            Fail("E0003", "a `while let` has no `else`", rest.m_Span);
            return {};
        }
        rest.m_Body = k_Stop(rest.m_Span);
    }
    if (At("else"))
    {
        Fail("E0003", "a `while let` has no `else`", Peek().m_Span);
        return {};
    }
    auto body = MakeStmt();
    body->m_Kind = Stmt::Kind::Block;
    body->m_Span = inner->m_Span;
    body->m_Statements.push_back(std::move(inner));
    loop->m_Body = std::move(body);
    loop->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    return loop;
}

auto Parser::ParseIfLetPattern(S st) -> S
{
    auto match = MakeExpr();
    match->m_Kind = Expr::Kind::Match;
    match->m_Span.m_Start = st->m_Span.m_Start;
    auto arm = MakeMatchArm();
    arm->m_Span.m_Start = Peek().m_Span.m_Start;
    ParseMatchPattern(*arm);
    Need("=");
    auto scrut = ParseExpression(1, false);
    if (m_Stopped)
    {
        return {};
    }
    match->m_Args.push_back(std::move(scrut));
    const size_t k_OuterLocals = m_LocalNames.size();
    m_LocalNames.insert(m_LocalNames.end(), arm->m_Bindings.begin(), arm->m_Bindings.end());
    arm->m_Body = ParseBlock(); // R8 carry: pattern bindings are capturable locals
    m_LocalNames.resize(k_OuterLocals);
    if (m_Stopped)
    {
        return {};
    }
    arm->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    auto rest = MakeMatchArm();
    rest->m_Wildcard = true;
    rest->m_Span.m_Start = m_Tokens[m_Position - 1].m_Span.m_End;
    if (Eat("else"))
    {
        rest->m_Span.m_Start = m_Tokens[m_Position - 1].m_Span.m_Start;
        rest->m_Body = At("if") ? ParseStatement() : ParseBlock();
        if (m_Stopped)
        {
            return {};
        }
    }
    else
    {
        rest->m_Body = MakeStmt();
        rest->m_Body->m_Kind = Stmt::Kind::Block;
        rest->m_Body->m_Span = {rest->m_Span.m_Start, rest->m_Span.m_Start};
    }
    rest->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    match->m_Arms.push_back(std::move(arm));
    match->m_Arms.push_back(std::move(rest));
    match->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    st->m_Kind = Stmt::Kind::Match;
    st->m_IfLetPattern = true;
    st->m_Expr = std::move(match);
    st->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    return st;
}

void Parser::ParseIfArm(MatchArm& arm)
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return;
    }
    auto b = MakeStmt();
    b->m_Kind = Stmt::Kind::Block;
    const auto k_Opening = Need("{");
    if (m_Stopped)
    {
        return;
    }
    b->m_Span.m_Start = k_Opening.m_Span.m_Start;
    // One line when the whole chain fits and every arm is just its value, else
    // laid out like a match body; no line break after its `}` (`if c { a } else {
    // b } + 1`).
    Mark(k_Opening, SyntaxLayout::Role::IfArm);
    const size_t k_OuterLocals = m_LocalNames.size();
    const bool k_OuterTail = m_TailAllowed; // a nested `if` expression is the outer arm's tail
    bool tail = false;
    while (!At("}") && Peek().m_Kind != Token::Kind::End)
    {
        const auto k_Origin = m_Position;
        m_TailAllowed = true;
        m_TailFound = false;
        const bool k_NestedIf = At("if") && m_Position + 1 < m_Tokens.size() &&
                                m_Tokens[m_Position + 1].m_Text != "(" && m_Tokens[m_Position + 1].m_Text != "let";
        auto st = k_NestedIf ? ParseSimpleStatement() : ParseStatement();
        m_TailAllowed = false;
        if (m_Stopped)
        {
            m_Spliced.clear();
            if (Recover(k_Origin, RecoverySite::Statement) == Recovery::Propagate)
            {
                m_TailAllowed = k_OuterTail;
                m_TailFound = false;
                m_LocalNames.resize(std::min(m_LocalNames.size(), k_OuterLocals));
                return;
            }
            m_Stopped = false;
            ++m_Resyncs;
            continue;
        }
        b->m_Statements.push_back(std::move(st));
        for (auto& part : m_Spliced)
        {
            b->m_Statements.push_back(std::move(part));
        }
        m_Spliced.clear();
        if (m_TailFound)
        {
            tail = true;
            break;
        }
    }
    m_TailAllowed = k_OuterTail;
    m_TailFound = false;
    m_LocalNames.resize(std::min(m_LocalNames.size(), k_OuterLocals));
    const auto k_Closing = Need("}");
    if (m_Stopped)
    {
        return;
    }
    b->m_Span.m_End = k_Closing.m_Span.m_End;
    arm.m_Span.m_End = b->m_Span.m_End;
    if (tail)
    {
        arm.m_Expr = std::move(b->m_Statements.back()->m_Expr);
        b->m_Statements.pop_back();
    }
    if (!tail || !b->m_Statements.empty())
    {
        arm.m_Body = std::move(b);
    }
}

auto Parser::ParseBlock() -> S
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return {};
    }
    auto b = MakeStmt();
    b->m_Kind = Stmt::Kind::Block;
    const auto k_Opening = Need("{");
    if (m_Stopped)
    {
        return {};
    }
    b->m_Span.m_Start = k_Opening.m_Span.m_Start;
    Mark(k_Opening, SyntaxLayout::Role::Block);
    const size_t k_OuterLocals = m_LocalNames.size();
    const bool k_OuterTail = std::exchange(m_TailAllowed, false); // D1107: nested block
    while (!At("}") && Peek().m_Kind != Token::Kind::End)
    {
        const auto k_Origin = m_Position;
        auto st = ParseStatement();
        if (m_Stopped)
        {
            m_Spliced.clear();
            if (Recover(k_Origin, RecoverySite::Statement) == Recovery::Propagate)
            {
                m_LocalNames.resize(std::min(m_LocalNames.size(), k_OuterLocals));
                m_TailAllowed = k_OuterTail;
                return {};
            }
            m_Stopped = false;
            ++m_Resyncs;
            continue;
        }
        b->m_Statements.push_back(std::move(st));
        for (auto& part : m_Spliced)
        {
            b->m_Statements.push_back(std::move(part));
        }
        m_Spliced.clear();
    }
    m_LocalNames.resize(std::min(m_LocalNames.size(), k_OuterLocals)); // names end with the block
    m_TailAllowed = k_OuterTail;
    const auto k_Closing = Need("}");
    if (m_Stopped)
    {
        return {};
    }
    b->m_Span.m_End = k_Closing.m_Span.m_End;
    return b;
}

auto Parser::ValueExpr(bool allowGuardExit) -> E
{
    auto first = ParseExpression(1, true, false, allowGuardExit);
    if (m_Stopped)
    {
        return {};
    }
    if (!At("..") && !At("..="))
    {
        return first;
    }
    const auto k_Dots = Take();
    const bool k_Inclusive = k_Dots.m_Text == "..=";
    (k_Inclusive ? m_InclusiveRangeUsed : m_RangeValueUsed) = true;
    auto last = ParseExpression();
    if (m_Stopped)
    {
        return {};
    }
    auto range = Synthetic(Expr::Kind::Initializer, k_Inclusive ? k_InclusiveRangeAlias : k_RangeAlias,
                           {first->m_Span.m_Start, last->m_Span.m_End});
    range->m_FieldNames = {"start", "end"};
    range->m_Args.push_back(std::move(first));
    range->m_Args.push_back(std::move(last));
    TreeLimit(*range);
    if (m_Stopped)
    {
        return {};
    }
    return range;
}

auto Parser::DestructureFollows() const -> bool
{
    if (!(At("let") || At("var")) || m_Position + 1 >= m_Tokens.size())
    {
        return false;
    }
    if (m_Tokens[m_Position + 1].m_Text == "(" || m_Tokens[m_Position + 1].m_Text == "{")
    {
        return true;
    }
    if (m_Position + 2 >= m_Tokens.size() || m_Tokens[m_Position + 1].m_Kind != Token::Kind::Word)
    {
        return false;
    }
    const auto& next = m_Tokens[m_Position + 2].m_Text;
    return next == "{" || next == "::" || next == "<";
}

auto Parser::ParseBindingPattern(bool defaultMut) -> Parser::BindingPattern
{
    const Guard k_Guard(*this);
    BindingPattern result;
    if (!k_Guard)
    {
        return result;
    }
    if (At("("))
    {
        result.m_Kind = BindingPattern::Kind::Tuple;
        const auto k_Opening = Need("(");
        if (m_Stopped)
        {
            return result;
        }
        Mark(k_Opening, SyntaxLayout::Role::List);
        if (At(")"))
        {
            Fail("E0003", "a tuple pattern needs at least 2 elements",
                 Span{k_Opening.m_Span.m_Start, Peek().m_Span.m_End});
            return result;
        }
        while (!At(")"))
        {
            if (Eat(".."))
            {
                result.m_Rest = true;
                if (Eat(",") && !At(")"))
                {
                    Fail("E0003", "'..' must be the last element of a tuple pattern", Peek().m_Span);
                    return result;
                }
                break;
            }
            const size_t k_Idx = result.m_Arity++;
            auto sub = ParseBindingElement(defaultMut);
            if (m_Stopped)
            {
                return result;
            }
            const Span k_ElSpan = sub.m_Span;
            result.m_Fields.push_back(BindingPattern::Field{std::to_string(k_Idx), k_ElSpan,
                                                            std::make_unique<BindingPattern>(std::move(sub))});
            if (!Eat(","))
            {
                break;
            }
        }
        const auto k_Closing = Need(")");
        if (m_Stopped)
        {
            return result;
        }
        result.m_Span = {k_Opening.m_Span.m_Start, k_Closing.m_Span.m_End};
        if (result.m_Arity == 0)
        {
            FailNote("E0003", "use `discard expr;` instead of an empty tuple pattern", result.m_Span,
                     "write `discard expr;` to explicitly discard a value");
            return result;
        }
        if (result.m_Arity == 1 && !result.m_Rest)
        {
            Fail("E0003",
                 "a single-element tuple pattern is not valid (tuples have at least "
                 "2 elements)",
                 result.m_Span);
            return result;
        }
        return result;
    }
    result.m_Kind = BindingPattern::Kind::Struct;
    const Span k_Start = Peek().m_Span;
    if (!At("{"))
    {
        result.m_StructType = ParseType();
        if (m_Stopped)
        {
            return result;
        }
    }
    const auto k_Opening = Need("{");
    if (m_Stopped)
    {
        return result;
    }
    Mark(k_Opening, SyntaxLayout::Role::List);
    while (!At("}"))
    {
        if (Eat(".."))
        {
            result.m_Rest = true;
            if (Eat(",") && !At("}"))
            {
                Fail("E0003", "'..' must be the last item in a struct pattern", Peek().m_Span);
                return result;
            }
            break;
        }
        const bool k_SawVar = Eat("var");
        const auto k_Field = ParseIdentifier();
        if (m_Stopped)
        {
            return result;
        }
        if (Eat(":"))
        {
            if (k_SawVar)
            {
                Fail("E0003", "put `var` on the bound variable name after ':'", k_Field.m_Span);
                return result;
            }
            auto sub = ParseBindingElement(defaultMut);
            if (m_Stopped)
            {
                return result;
            }
            result.m_Fields.push_back(BindingPattern::Field{k_Field.m_Text, k_Field.m_Span,
                                                            std::make_unique<BindingPattern>(std::move(sub))});
        }
        else
        {
            auto leaf = std::make_unique<BindingPattern>();
            leaf->m_Kind = BindingPattern::Kind::Name;
            leaf->m_Span = k_Field.m_Span;
            leaf->m_Name = k_Field.m_Text;
            leaf->m_Mut = k_SawVar || defaultMut;
            result.m_Fields.push_back(BindingPattern::Field{k_Field.m_Text, k_Field.m_Span, std::move(leaf)});
        }
        if (!Eat(","))
        {
            break;
        }
    }
    const auto k_Closing = Need("}");
    if (m_Stopped)
    {
        return result;
    }
    result.m_Span = {k_Start.m_Start, k_Closing.m_Span.m_End};
    return result;
}

auto Parser::ParseBindingElement(bool defaultMut) -> Parser::BindingPattern
{
    if (At("(") || At("{") || TypedStructPatternFollows())
    {
        return ParseBindingPattern(defaultMut);
    }
    BindingPattern el;
    if (Eat("_"))
    {
        el.m_Kind = BindingPattern::Kind::Wildcard;
        el.m_Span = m_Tokens[m_Position - 1].m_Span;
        return el;
    }
    if (At(".") || ResultPatternFollows())
    {
        Fail("E0003",
             "a variant pattern can fail to match: destructure it with `match` or "
             "`if let`, not `let` / `for`",
             Peek().m_Span);
        return el;
    }
    const Span k_Start = Peek().m_Span;
    const bool k_Mut = Eat("var") || defaultMut;
    const auto k_Id = ParseIdentifier();
    if (m_Stopped)
    {
        return el;
    }
    if (k_Id.m_Text == "_")
    {
        el.m_Kind = BindingPattern::Kind::Wildcard;
        el.m_Span = k_Id.m_Span;
        if (k_Mut && !defaultMut)
        {
            Fail("E0003", "wildcard '_' cannot be bound with 'var'", k_Start);
            return el;
        }
        return el;
    }
    el.m_Kind = BindingPattern::Kind::Name;
    el.m_Span = {k_Start.m_Start, k_Id.m_Span.m_End};
    el.m_Name = k_Id.m_Text;
    el.m_Mut = k_Mut;
    return el;
}

void Parser::CollectBindingNames(const BindingPattern& bp, std::vector<std::string>& out)
{
    if (bp.m_Kind == BindingPattern::Kind::Name)
    {
        out.push_back(bp.m_Name);
        return;
    }
    for (const auto& f : bp.m_Fields)
    {
        if (f.m_Sub)
        {
            CollectBindingNames(*f.m_Sub, out);
        }
    }
}

auto Parser::BuildDestructureInfo(const BindingPattern& bp, bool allowRef) -> std::shared_ptr<Stmt::Destructure>
{
    auto d = std::make_shared<Stmt::Destructure>();
    d->m_Tuple = bp.m_Kind == BindingPattern::Kind::Tuple;
    d->m_Arity = bp.m_Arity;
    d->m_Rest = bp.m_Rest;
    d->m_AllowRef = allowRef;
    if (bp.m_StructType)
    {
        d->m_Type = *bp.m_StructType;
    }
    for (const auto& f : bp.m_Fields)
    {
        const bool k_Wild = !f.m_Sub || f.m_Sub->m_Kind == BindingPattern::Kind::Wildcard;
        if (d->m_Tuple && k_Wild)
        {
            continue;
        }
        if (d->m_Tuple)
        {
            d->m_Indices.push_back(std::stoul(f.m_Key));
        }
        d->m_Fields.push_back(f.m_Key);
        d->m_Spans.push_back(f.m_Span);
        if (k_Wild)
        {
            d->m_Names.emplace_back("_");
        }
        else if (f.m_Sub->m_Kind == BindingPattern::Kind::Name)
        {
            d->m_Names.push_back(f.m_Sub->m_Name);
        }
        else
        {
            d->m_Names.emplace_back("$nested");
        }
    }
    return d;
}

void Parser::SplicePatternElements(const std::string& hidden, const BindingPattern& bp, Span endSpan, bool allowRef,
                                   std::vector<S>& out, bool recordLocals)
{
    for (const auto& f : bp.m_Fields)
    {
        if (!f.m_Sub || f.m_Sub->m_Kind == BindingPattern::Kind::Wildcard)
        {
            continue;
        }
        auto member = Synthetic(Expr::Kind::Member, f.m_Key, f.m_Span);
        member->m_Args.push_back(Synthetic(Expr::Kind::Name, hidden, f.m_Span));
        auto moved = Synthetic(Expr::Kind::Move, "move", f.m_Span);
        moved->m_Args.push_back(std::move(member));
        if (f.m_Sub->m_Kind == BindingPattern::Kind::Name)
        {
            auto binding = HiddenBinding(f.m_Sub->m_Name, f.m_Sub->m_Mut, std::move(moved), f.m_Sub->m_Span);
            binding->m_DestructurePart = true;
            if (recordLocals)
            {
                m_LocalNames.push_back(f.m_Sub->m_Name);
            }
            out.push_back(std::move(binding));
        }
        else
        {
            const auto k_SubHidden = "$d" + std::to_string(++m_HiddenDestructures);
            auto sub = HiddenBinding(k_SubHidden, false, std::move(moved), f.m_Span);
            sub->m_DestructurePart = true;
            sub->m_Destructure = BuildDestructureInfo(*f.m_Sub, allowRef);
            out.push_back(std::move(sub));
            SplicePatternElements(k_SubHidden, *f.m_Sub, f.m_Span, allowRef, out, recordLocals);
        }
    }
    auto end = MakeStmt();
    end->m_Kind = Stmt::Kind::Discard;
    end->m_Expr = Synthetic(Expr::Kind::Name, hidden, endSpan);
    end->m_Span = endSpan;
    end->m_DestructurePart = true;
    end->m_DestructureEnd = true;
    out.push_back(std::move(end));
}

auto Parser::ParseDestructure(bool semicolon) -> S
{
    const auto k_Keyword = Take();
    const auto k_Pattern = ParseBindingPattern(k_Keyword.m_Text == "var");
    if (m_Stopped)
    {
        return {};
    }
    std::optional<Type> annotation;
    if (Eat(":"))
    {
        annotation = ParseType();
        if (m_Stopped)
        {
            return {};
        }
    }
    Need("=");
    auto value = ValueExpr();
    if (m_Stopped)
    {
        return {};
    }
    if (!semicolon)
    {
        Fail("E0003", "a destructuring `let` is a statement of its own", k_Keyword.m_Span);
        return {};
    }
    Need(";");
    if (m_Stopped)
    {
        return {};
    }
    const Span k_Span{k_Keyword.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
    const auto k_Hidden = "$d" + std::to_string(++m_HiddenDestructures);
    auto head = HiddenBinding(k_Hidden, false, std::move(value), k_Span);
    head->m_Annotation = std::move(annotation);
    head->m_Destructure = BuildDestructureInfo(k_Pattern, false);
    SplicePatternElements(k_Hidden, k_Pattern, k_Span, false, m_Spliced, true);
    return head;
}

auto Parser::ParseSimpleStatement(bool semicolon) -> S
{
    if (m_Stopped)
    {
        return {};
    }
    if (DestructureFollows())
    {
        return ParseDestructure(semicolon);
    }
    auto st = MakeStmt();
    st->m_Span.m_Start = Peek().m_Span.m_Start;
    bool isAsyncLet = false;
    if (At("async") && m_Position + 1 < m_Tokens.size() &&
        (m_Tokens[m_Position + 1].m_Text == "let" || m_Tokens[m_Position + 1].m_Text == "var"))
    {
        const Span k_AsyncSpan = Peek().m_Span;
        Take(); // `async`
        if (!semicolon)
        {
            Fail("E0003", "`async let` is only allowed as a block statement", k_AsyncSpan);
            return {};
        }
        if (At("var"))
        {
            Fail("E0003", "`async let` bindings are immutable; use `async let`", Peek().m_Span);
            return {};
        }
        isAsyncLet = true;
    }
    if (At("let") || At("var"))
    {
        st->m_Kind = Stmt::Kind::Binding;
        st->m_AsyncLet = isAsyncLet;
        st->m_MutableBinding = Take().m_Text == "var";
        if (At("_"))
        {
            FailNote("E0003", "'let _ = ...' is not valid; use 'discard ...;'", Peek().m_Span,
                     "to ignore a value, write `discard expr;`");
            return {};
        }
        const auto k_Name = ParseIdentifier();
        if (m_Stopped)
        {
            return {};
        }
        st->m_Name = k_Name.m_Text;
        m_LocalNames.push_back(st->m_Name);
        if (Eat(":"))
        {
            st->m_Annotation = ParseType();
            if (m_Stopped)
            {
                return {};
            }
        }
        if (At(";"))
        {
            Fail("E0901", "uninitialized locals are not supported; initialize this binding", Peek().m_Span);
            return {};
        }
        Need("=");
        const bool k_AllowGuardExit = !isAsyncLet && semicolon;
        st->m_Expr = ValueExpr(k_AllowGuardExit);
        if (m_Stopped)
        {
            return {};
        }
        if (k_AllowGuardExit && GuardExitFollows())
        {
            Take(); // `??`
            auto exitStmt = MakeStmt();
            const auto k_ExitTok = Take();
            exitStmt->m_Span = k_ExitTok.m_Span;
            if (k_ExitTok.m_Text == "return")
            {
                exitStmt->m_Kind = Stmt::Kind::Return;
                if (!At(";"))
                {
                    exitStmt->m_Expr = ValueExpr();
                    if (m_Stopped)
                    {
                        return {};
                    }
                    exitStmt->m_Span.m_End = exitStmt->m_Expr->m_Span.m_End;
                }
            }
            else if (k_ExitTok.m_Text == "break")
            {
                exitStmt->m_Kind = Stmt::Kind::Break;
            }
            else
            {
                exitStmt->m_Kind = Stmt::Kind::Continue;
            }
            auto source = std::move(st->m_Expr);
            const Span k_ExitSpan = exitStmt->m_Span;
            auto match = MakeExpr();
            match->m_Kind = Expr::Kind::Match;
            match->m_Text = "if let";
            match->m_Span = {source->m_Span.m_Start, k_ExitSpan.m_End};
            match->m_Args.push_back(std::move(source));
            auto then = MakeMatchArm();
            then->m_Span = k_Name.m_Span;
            then->m_Bindings.push_back("$guard");
            then->m_Expr = Synthetic(Expr::Kind::Name, "$guard", k_Name.m_Span);
            auto otherwise = MakeMatchArm();
            otherwise->m_Wildcard = true;
            otherwise->m_Span = k_ExitSpan;
            auto exitBlock = MakeStmt();
            exitBlock->m_Kind = Stmt::Kind::Block;
            exitBlock->m_Span = k_ExitSpan;
            exitBlock->m_Statements.push_back(std::move(exitStmt));
            otherwise->m_Body = std::move(exitBlock);
            match->m_Arms.push_back(std::move(then));
            match->m_Arms.push_back(std::move(otherwise));
            TreeLimit(*match);
            if (m_Stopped)
            {
                return {};
            }
            st->m_Expr = std::move(match);
        }
    }
    else
    {
        st->m_Expr = ParseExpression();
        if (m_Stopped)
        {
            return {};
        }
        st->m_Kind = Stmt::Kind::Expression;
        static const std::set<std::string> k_Assignment = {
            "=", "+=", "-=", "*=", "/=", "%=", "&=", "|=", "^=", "<<=", ">>=", "+%=", "-%=", "*%="};
        if (k_Assignment.contains(Peek().m_Text))
        {
            st->m_Kind = Stmt::Kind::Assign;
            st->m_Op = Take().m_Text;
            if (st->m_Expr->m_Kind == Expr::Kind::Initializer && st->m_Expr->m_Text == "$tuple")
            {
                FailNote("E0106", "destructuring assignment is not supported", st->m_Expr->m_Span,
                         "use `swap(&mut a, &mut b)` or separate assignments");
                return {};
            }
            if (st->m_Expr->m_Kind != Expr::Kind::Name && st->m_Expr->m_Kind != Expr::Kind::Member &&
                st->m_Expr->m_Kind != Expr::Kind::Dereference && st->m_Expr->m_Kind != Expr::Kind::Index)
            {
                Fail("E0106", "assignment requires an addressable place", st->m_Expr->m_Span);
                return {};
            }
            st->m_Place = std::move(st->m_Expr);
            st->m_Expr = ValueExpr();
            if (m_Stopped)
            {
                return {};
            }
        }
    }
    if (semicolon && m_TailAllowed && st->m_Kind == Stmt::Kind::Expression && At("}"))
    {
        m_TailFound = true; // D1107: an `if` expression arm's value
    }
    else if (semicolon)
    {
        if (st->m_Kind == Stmt::Kind::Expression && At("}"))
        {
            FailNote("E0003", "expected ';', found '}'", Peek().m_Span,
                     "a block never yields its last expression: end it with `;`, or write "
                     "`return value;` (Agni has no implicit tail return)");
            return {};
        }
        Need(";");
        if (m_Stopped)
        {
            return {};
        }
    }
    st->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    return st;
}

auto Parser::AtCondition() const -> bool
{
    if (!At("@") || m_Position + 2 >= m_Tokens.size() || m_Tokens[m_Position + 2].m_Text != "::")
    {
        return false;
    }
    const auto& space = m_Tokens[m_Position + 1].m_Text;
    return space == "target" ||
           (space == "build" && m_Position + 3 < m_Tokens.size() &&
            (m_Tokens[m_Position + 3].m_Text == "feature" || m_Tokens[m_Position + 3].m_Text == "profile" ||
             m_Tokens[m_Position + 3].m_Text == "test"));
}

auto Parser::GatedPart(const char* what) -> std::vector<TargetPredicate>
{
    const size_t k_Start = Peek().m_Span.m_Start;
    auto conditions = ParseTargetAnnotations();
    if (m_Stopped)
    {
        return {};
    }
    if (!m_Builtins.empty() || !m_UserAnnotations.empty())
    {
        m_Builtins.clear();
        m_UserAnnotations.clear();
        Fail("E0122", std::string("a ") + what + " takes conditions only", Span{k_Start, Peek().m_Span.m_Start});
        return {};
    }
    return conditions;
}

auto Parser::ParseStatement() -> S
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return {};
    }
    if (At("{"))
    {
        return ParseBlock();
    }
    if (AtCondition())
    {
        // H5.4 (spec 16 rule 5): conditions on a block statement; no `else`
        // (D-H5.9).
        const size_t k_Start = Peek().m_Span.m_Start;
        auto conditions = ParseTargetAnnotations();
        if (m_Stopped)
        {
            return {};
        }
        if (!m_Builtins.empty() || !m_UserAnnotations.empty() || !At("{"))
        {
            Fail("E0122",
                 "conditions inside a function attach to block statements only: "
                 "`@target::os(\"windows\") { .. }`",
                 At("{") ? Span{k_Start, Peek().m_Span.m_Start} : Peek().m_Span);
            return {};
        }
        auto inner = ParseBlock();
        if (m_Stopped)
        {
            return {};
        }
        inner->m_Span.m_Start = k_Start;
        m_ConditionBlocks.push_back({std::move(conditions), inner.Get(), nullptr, nullptr, k_Start});
        return inner;
    }
    if (At("unsafe") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "{")
    {
        const auto k_Start = Take().m_Span.m_Start;
        auto inner = ParseBlock();
        if (m_Stopped)
        {
            return {};
        }
        inner->m_UnsafeBlock = true;
        inner->m_Span.m_Start = k_Start;
        return inner;
    }
    auto st = MakeStmt();
    st->m_Span.m_Start = Peek().m_Span.m_Start;
    // L5 (history.md#core-ergonomics section 5, D643): `name: while (...)` /
    // `name: for (...)`.
    if (!m_TypeRemainder && Peek().m_Kind == Token::Kind::Word && !ReservedWord(Peek().m_Text) &&
        m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == ":")
    {
        const auto k_Label = Take();
        Take();
        if (!At("while") && !At("for") &&
            !(At("const") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "for"))
        {
            const bool k_HasFollowing = Peek().m_Kind != Token::Kind::End && !At(";") && !At("}");
            std::string message = "a label must precede a 'while' or 'for' loop";
            if (k_HasFollowing)
            {
                message += "; '{ ... }' in statement position is parsed as a block, not an unnamed record literal — "
                           "if you meant a record literal, write the type name before '{ ... }' (e.g. 'Point { x: 1, "
                           "y: 2 }')";
            }
            Diagnostic diag{"E0913", std::move(message), k_Label.m_Span, m_Source.Locate(k_Label.m_Span)};
            if (k_HasFollowing)
            {
                auto& facts = diag.m_Facts.emplace("error", "loop_label", "label");
                facts.m_Notes.emplace_back(
                    "'{ ... }' in statement position is parsed as a block, not an unnamed record literal; write the "
                    "type name before '{ ... }' (e.g. 'Point { x: 1, y: 2 }')");
            }
            Fail(std::move(diag));
            return {};
        }
        st->m_Label = k_Label.m_Text;
    }
    if (At("match"))
    {
        st->m_Expr = ParseExpression(1, true, true);
        if (m_Stopped)
        {
            return {};
        }
        if (m_TailAllowed && At("}"))
        {
            st->m_Kind = Stmt::Kind::Expression; // D1107: a match as an `if` expression arm's value
            m_TailFound = true;
        }
        else if (st->m_Expr->m_Kind == Expr::Kind::Match)
        {
            st->m_Kind = Stmt::Kind::Match;
            Eat(";");
        }
        else
        {
            st->m_Kind = Stmt::Kind::Expression;
            Need(";");
        }
    }
    else if (Eat("if"))
    {
        st->m_Kind = Stmt::Kind::If;
        if (Eat("let"))
        {
            if (!LetNameForm())
            {
                return ParseIfLetPattern(std::move(st));
            }
            st->m_Kind = Stmt::Kind::IfLet;
            const auto k_Name = ParseIdentifier();
            if (m_Stopped)
            {
                return {};
            }
            st->m_Name = k_Name.m_Text;
            m_LocalNames.push_back(st->m_Name);
            Need("=");
            st->m_Condition = ParseExpression(1, false);
        }
        else
        {
            const auto k_Lparen = Need("(");
            if (m_Stopped)
            {
                return {};
            }
            Mark(k_Lparen, SyntaxLayout::Role::Control);
            st->m_Condition = ParseExpression();
            Need(")");
        }
        st->m_Body = ParseBlock();
        if (!m_Stopped && Eat("else"))
        {
            st->m_Otherwise = At("if") ? ParseStatement() : ParseBlock();
        }
    }
    else if (Eat("while"))
    {
        st->m_Kind = Stmt::Kind::While;
        if (At("let"))
        {
            return ParseWhileLet(std::move(st));
        }
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return {};
        }
        Mark(k_Lparen, SyntaxLayout::Role::Control);
        st->m_Condition = ParseExpression();
        Need(")");
        st->m_Body = ParseBlock();
    }
    else if (Eat("for"))
    {
        st->m_Kind = Stmt::Kind::For;
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return {};
        }
        Mark(k_Lparen, SyntaxLayout::Role::Control);
        if (ForInPatternFollows())
        {
            return ParseRangeFor(std::move(st));
        }
        if (!At(";"))
        {
            st->m_Init = ParseSimpleStatement(false);
        }
        Need(";");
        if (m_Stopped)
        {
            return {};
        }
        if (!At(";"))
        {
            st->m_Condition = ParseExpression();
        }
        Need(";");
        if (m_Stopped)
        {
            return {};
        }
        if (!At(")"))
        {
            st->m_Increment = ParseSimpleStatement(false);
        }
        Need(")");
        if (m_Stopped)
        {
            return {};
        }
        st->m_Body = ParseBlock();
    }
    else if (At("const") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "for")
    {
        Take(); // const
        Take(); // for
        st->m_Kind = Stmt::Kind::ConstFor;
        auto info = std::make_shared<Stmt::ConstForInfo>();
        if (At("<"))
        {
            info->m_Bounds = ParseGenericParams();
            if (m_Stopped)
            {
                return {};
            }
            for (const auto& p : info->m_Bounds)
            {
                if (p.m_ConstType)
                {
                    Fail("E0003", "`const` parameters are not allowed on `const for`", p.m_Span);
                    return {};
                }
                if (p.m_DefaultType)
                {
                    Fail("E0003", "type defaults are not allowed on `const for`", p.m_Span);
                    return {};
                }
            }
        }
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return {};
        }
        Mark(k_Lparen, SyntaxLayout::Role::Control);
        const auto k_Var = ParseIdentifier();
        if (m_Stopped)
        {
            return {};
        }
        info->m_VarName = k_Var.m_Text;
        info->m_VarSpan = k_Var.m_Span;
        if (!Eat("in"))
        {
            Fail("E0003", "expected 'in' in `const for` header", Peek().m_Span);
            return {};
        }
        st->m_Expr = ParseExpression();
        Need(")");
        if (m_Stopped)
        {
            return {};
        }
        st->m_ConstFor = std::move(info);
        const auto k_SavedTypes = m_TypeParameterNames;
        const auto k_SavedLocals = m_LocalNames;
        struct RestoreConstFor
        {
            std::vector<std::string>& m_Types;
            std::vector<std::string> m_SavedT;
            std::vector<std::string>& m_Locals;
            std::vector<std::string> m_SavedL;
            ~RestoreConstFor()
            {
                m_Types = std::move(m_SavedT);
                m_Locals = std::move(m_SavedL);
            }
        };
        const RestoreConstFor k_Restore{m_TypeParameterNames, k_SavedTypes, m_LocalNames, k_SavedLocals};
        for (const auto& p : st->m_ConstFor->m_Bounds)
        {
            m_TypeParameterNames.push_back(p.m_Name);
        }
        m_LocalNames.push_back(st->m_ConstFor->m_VarName);
        st->m_Body = ParseBlock();
    }
    else if (Eat("discard"))
    {
        st->m_Kind = Stmt::Kind::Discard;
        st->m_Expr = ParseExpression();
        Need(";");
    }
    else if (At("consume") && m_Position + 1 < m_Tokens.size() &&
             m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word &&
             (m_Tokens[m_Position + 1].m_Text == "self" ||
              (m_Position + 2 < m_Tokens.size() && m_Tokens[m_Position + 2].m_Text == ";")))
    {
        Take();
        const Token k_Target = ParseIdentifier();
        if (m_Stopped)
        {
            return {};
        }
        if (k_Target.m_Text != "self")
        {
            Fail("E0003", "'consume' only ends 'self': write 'consume self;'", k_Target.m_Span);
            return {};
        }
        auto name = MakeExpr();
        name->m_Kind = Expr::Kind::Name;
        name->m_Text = k_Target.m_Text;
        name->m_Span = k_Target.m_Span;
        st->m_Kind = Stmt::Kind::Discard;
        st->m_DestructureEnd = true;
        st->m_ConsumeSelf = true;
        st->m_Expr = std::move(name);
        Need(";");
    }
    else if (Eat("defer"))
    {
        st->m_Kind = Stmt::Kind::Defer;
        st->m_Body = ParseStatement();
    }
    else if (At("yield"))
    {
        const auto k_Mark = SaveBodyMark();
        std::vector<std::pair<size_t, SyntaxLayout::Role>> savedRoles;
        size_t savedTypePaths = 0;
        if (m_Layout)
        {
            savedRoles = m_Layout->m_Roles;
            savedTypePaths = m_Layout->m_TypePaths.size();
        }
        const auto k_SavedLocals = m_LocalNames.size();
        auto simple = ParseSimpleStatement();
        if (!m_Stopped)
        {
            return simple;
        }
        const bool k_PostYieldSyntaxError =
            k_Mark.m_Pos + 1 < m_Tokens.size() &&
            (m_Tokens[k_Mark.m_Pos + 1].m_Text == ";" || m_Tokens[k_Mark.m_Pos + 1].m_Text == "." ||
             m_Tokens[k_Mark.m_Pos + 1].m_Text == "::" || m_Tokens[k_Mark.m_Pos + 1].m_Text == "(" ||
             m_Tokens[k_Mark.m_Pos + 1].m_Text == "=" ||
             (m_Tokens[k_Mark.m_Pos + 1].m_Text.size() >= 2 && m_Tokens[k_Mark.m_Pos + 1].m_Text.back() == '=' &&
              m_Tokens[k_Mark.m_Pos + 1].m_Text != "=="));
        const bool k_ReachedAssign = [&]
        {
            for (size_t k = k_Mark.m_Pos + 1; k < m_Position && k < m_Tokens.size(); ++k)
            {
                const auto& t = m_Tokens[k].m_Text;
                if (t == "=" || t == "+=" || t == "-=" || t == "*=" || t == "/=" || t == "%=" || t == "&=" ||
                    t == "|=" || t == "^=" || t == "<<=" || t == ">>=" || t == "+%=" || t == "-%=" || t == "*%=")
                {
                    return true;
                }
            }
            return false;
        }();
        if (k_Mark.m_Pos + 1 >= m_Tokens.size() || k_PostYieldSyntaxError || k_ReachedAssign)
        {
            return {};
        }
        const Span k_WordSpan = m_Tokens[k_Mark.m_Pos].m_Span;
        RestoreBodyMark(k_Mark);
        if (m_Layout)
        {
            m_Layout->m_Roles = std::move(savedRoles);
            m_Layout->m_TypePaths.resize(savedTypePaths);
        }
        m_LocalNames.resize(k_SavedLocals);
        m_Stopped = false;
        FailNote("E0901", "`yield` has been removed with `gen fn`", k_WordSpan,
                 "implement `std::iter::Iterator` with `type Item = ...;` instead");
        return {};
    }
    else if (Eat("return"))
    {
        st->m_Kind = Stmt::Kind::Return;
        if (!At(";"))
        {
            st->m_Expr = ValueExpr();
        }
        Need(";");
    }
    else if (At("break") || At("continue"))
    {
        st->m_Kind = Take().m_Text == "break" ? Stmt::Kind::Break : Stmt::Kind::Continue;
        if (!At(";"))
        {
            st->m_Label = ParseIdentifier().m_Text;
        }
        Need(";");
    }
    else
    {
        static const std::set<std::string> k_Later = {"unsafe", "match", "discard", "drop", "const"};
        if (k_Later.contains(Peek().m_Text))
        {
            Fail("E0901", "statement feature '" + Peek().m_Text + "' is not implemented", Peek().m_Span);
            return {};
        }
        return ParseSimpleStatement();
    }
    if (m_Stopped)
    {
        return {};
    }
    st->m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
    return st;
}

} // namespace Agni::SyntaxInternal

namespace Agni
{
auto InclusiveRangeStep(Stmt& loop, const std::function<E(Span)>& counter, const std::function<E(Span)>& end,
                        const std::string& flag, Span head) -> S
{
    const auto k_Make = [&](Expr::Kind kind, std::string text)
    {
        auto e = MakeExpr();
        e->m_Kind = kind;
        e->m_Text = std::move(text);
        e->m_Span = head;
        return e;
    };
    const auto k_Block = [&](S inner)
    {
        auto st = MakeStmt();
        st->m_Kind = Stmt::Kind::Block;
        st->m_Span = head;
        st->m_Statements.push_back(std::move(inner));
        return st;
    };
    auto both = k_Make(Expr::Kind::Binary, "&&");
    both->m_Args.push_back(k_Make(Expr::Kind::Name, flag));
    both->m_Args.push_back(std::move(loop.m_Condition));
    loop.m_Condition = std::move(both);
    auto below = k_Make(Expr::Kind::Binary, "<");
    below->m_Args.push_back(counter(head));
    below->m_Args.push_back(end(head));
    auto stop = MakeStmt();
    stop->m_Kind = Stmt::Kind::Assign;
    stop->m_Op = "=";
    stop->m_Span = head;
    stop->m_Place = k_Make(Expr::Kind::Name, flag);
    stop->m_Expr = k_Make(Expr::Kind::Boolean, "false");
    auto step = MakeStmt();
    step->m_Kind = Stmt::Kind::If;
    step->m_Span = head;
    step->m_Condition = std::move(below);
    step->m_Body = k_Block(std::move(loop.m_Increment));
    step->m_Otherwise = k_Block(std::move(stop));
    loop.m_Increment = std::move(step);
    auto binding = MakeStmt();
    binding->m_Kind = Stmt::Kind::Binding;
    binding->m_Name = flag;
    binding->m_MutableBinding = true;
    binding->m_Expr = k_Make(Expr::Kind::Boolean, "true");
    binding->m_Span = head;
    return binding;
}
} // namespace Agni
