#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "DiagnosticRules.hpp"
#include "model/Annotation.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Declarations.hpp"
#include "model/Function.hpp"
#include "model/GenericParam.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Identifier.hpp"
#include "syntax/Layout.hpp"
#include "syntax/Literals.hpp"
#include "syntax/ParserInternal.hpp"
#include "syntax/Token.hpp"
#include "Target.hpp"

namespace Agni::SyntaxInternal
{

auto Parser::ParseTypeHead(FailsOwner owner) -> Type
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return Type{""};
    }
    if (Eat("&"))
    {
        MarkPrevious(SyntaxLayout::Role::Prefix);
        const auto k_Form = Eat("mut") ? Type::Form::MutableReference : Type::Form::SharedReference;
        auto inner = ParseTypeHead(owner);
        if (m_Stopped)
        {
            return Type{""};
        }
        return Type::Compose(k_Form, std::move(inner));
    }
    if (Eat("&&"))
    {
        // CX-279: `&&T` / `&&mut T` in type position is two `&` (the lexer's
        // longest match makes one `&&` token): `& &T` / `& &mut T`, as Rust splits
        // it.
        MarkPrevious(SyntaxLayout::Role::Prefix);
        const auto k_Form = Eat("mut") ? Type::Form::MutableReference : Type::Form::SharedReference;
        auto inner = ParseTypeHead(owner);
        if (m_Stopped)
        {
            return Type{""};
        }
        return Type::Compose(Type::Form::SharedReference, Type::Compose(k_Form, std::move(inner)));
    }
    if (Eat("own"))
    {
        auto inner = ParseTypeHead(owner);
        if (m_Stopped)
        {
            return Type{""};
        }
        return Type::Compose(Type::Form::Owner, std::move(inner));
    }
    // H2.1a: `const T*` qualifies the innermost pointee: the first `*` suffix is
    // const.
    const bool k_Constant = Eat("const");
    std::optional<Token> constantToken;
    if (k_Constant)
    {
        constantToken = m_Tokens[m_Position - 1];
    }
    bool pendingConst = k_Constant;
    bool outerConst = false; // the outermost suffix is the spelled `const` pointer
    auto result = ParseTypeAtom(owner);
    if (m_Stopped)
    {
        return Type{""};
    }
    // Postfix array / pointer suffixes apply left to right: `T[2][3]` is three
    // `T[2]` arrays, `T[4]*` a pointer to an array, `T*[4]` an array of pointers.
    // Each suffix is one nesting level for the shared limit: later passes recurse
    // per level.
    std::deque<Guard> suffixLevels;
    while (At("[") || ((At("*") || At("*=")) && !m_InCastType))
    {
        if (!suffixLevels.emplace_back(*this))
        {
            return Type{""};
        }
        if (At("*="))
        {
            // `let q:i32*=p;`: the lexer formed `*=`; take the `*` and leave `=`.
            SplitFirst(SyntaxLayout::Role::Suffix);
            result = Type::Compose(pendingConst ? Type::Form::ConstPointer : Type::Form::Pointer, std::move(result));
            outerConst = pendingConst;
            pendingConst = false;
            break;
        }
        if (At("*"))
        {
            Mark(Take(), SyntaxLayout::Role::Suffix);
            result = Type::Compose(pendingConst ? Type::Form::ConstPointer : Type::Form::Pointer, std::move(result));
            outerConst = pendingConst;
            pendingConst = false;
            continue;
        }
        outerConst = false;
        const auto k_Opening = Take();
        Mark(k_Opening, SyntaxLayout::Role::Tight);
        if (At("]"))
        {
            Fail("E0102", "unsized arrays exist only behind views; write Slice<T>", k_Opening.m_Span);
            return Type{""};
        }
        // The length is a constant expression folded during type resolution; keep
        // its spelling for display before resolution.
        const size_t k_First = m_Position;
        std::shared_ptr<const Expr> length;
        {
            const AstArenaPauseGuard k_Pause;
            length = ToSharedExpr(ParseExpression());
        }
        if (m_Stopped)
        {
            return Type{""};
        }
        std::string text;
        for (size_t i = k_First; i < m_Position; ++i)
        {
            const auto& piece = m_Tokens[i].m_Text;
            if (i > k_First && piece != ")" && piece != "::" && m_Tokens[i - 1].m_Text != "(" &&
                m_Tokens[i - 1].m_Text != "::")
            {
                text += ' ';
            }
            text += piece;
        }
        Need("]");
        if (m_Stopped)
        {
            return Type{""};
        }
        result = Type::Array(std::move(result), 0, text);
        result.m_LengthExpr = std::move(length);
    }
    if (pendingConst && constantToken)
    {
        Fail("E0003", "'const' in a type qualifies a raw pointee; write 'const T*'", constantToken->m_Span);
        return Type{""};
    }
    m_SpelledConstPointer = outerConst;
    return result;
}

auto Parser::ParseTypeArguments() -> std::shared_ptr<const TypeArguments>
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return nullptr;
    }
    const auto k_Langle = Need("<");
    if (m_Stopped)
    {
        return nullptr;
    }
    Mark(k_Langle, SyntaxLayout::Role::AngleOpen);
    if (At(">") || (Peek().m_Text.size() > 1 && Peek().m_Text.starts_with('>')))
    {
        Fail("E0003", "a type argument list needs at least one argument", Peek().m_Span);
        return nullptr;
    }
    TypeArguments arguments;
    do
    {
        if (At(","))
        {
            Fail("E0003", "empty type argument in generic argument list", Peek().m_Span);
            return nullptr;
        }
        TypeArgument argument;
        argument.m_Span.m_Start = Peek().m_Span.m_Start;
        if (Peek().m_Kind == Token::Kind::Number || Peek().m_Kind == Token::Kind::Char || At("-"))
        {
            if (At("-"))
            {
                Mark(Peek(), SyntaxLayout::Role::Prefix);
            }
            {
                const AstArenaPauseGuard k_Pause;
                argument.m_Value = ToSharedExpr(ParsePatternLiteral());
            }
        }
        else
        {
            argument.m_Type = ParseType();
        }
        if (m_Stopped)
        {
            return nullptr;
        }
        argument.m_Span.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        arguments.push_back(std::move(argument));
    } while (Eat(",") && !At(">"));
    CloseAngle();
    if (m_Stopped)
    {
        return nullptr;
    }
    return std::make_shared<const TypeArguments>(std::move(arguments));
}

auto Parser::ParseGenericParams() -> std::vector<GenericParam>
{
    std::vector<GenericParam> params;
    if (!At("<"))
    {
        return params;
    }
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return params;
    }
    Mark(Take(), SyntaxLayout::Role::AngleOpen);
    if (At(">"))
    {
        Fail("E0003", "a generic parameter list needs at least one parameter", Peek().m_Span);
        return params;
    }
    // R4d d5: a later parameter's bound may name an earlier one's associated type
    // (`<I: Iterator, F: Fn(I.Item): bool>`); the caller sets the final list
    // after.
    const auto k_OuterNames = m_TypeParameterNames;
    do
    {
        GenericParam param;
        // D-C216: `<linear T>` admits linear arguments (a prefix, not a bound).
        // `linear` followed by a name is the prefix; a lone `linear` is a parameter
        // named linear.
        if (At("linear") && !m_TypeRemainder && m_Position + 1 < m_Tokens.size() &&
            m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word)
        {
            Take();
            param.m_Linear = true;
        }
        // DF.3a (D122): `<ref T>` admits borrowed arguments; `<linear ref T>` both
        // (the order of `linear ref struct`). Same rule: a lone `ref` is a
        // parameter named ref.
        if (At("ref") && !m_TypeRemainder && m_Position + 1 < m_Tokens.size() &&
            m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word)
        {
            Take();
            param.m_Ref = true;
        }
        if ((param.m_Linear || param.m_Ref) && At("const"))
        {
            Fail("E0003",
                 param.m_Ref ? "`ref` does not apply to const parameters"
                             : "`linear` does not apply to const parameters",
                 Peek().m_Span);
            return {};
        }
        const bool k_Constant = !param.m_Linear && !param.m_Ref && Eat("const");
        const auto k_Name = ParseIdentifier();
        if (m_Stopped)
        {
            return {};
        }
        param.m_Name = k_Name.m_Text;
        param.m_Span = k_Name.m_Span;
        m_TypeParameterNames.push_back(param.m_Name);
        if (k_Constant)
        {
            Need(":");
            param.m_ConstType = ParseType();
            if (m_Stopped)
            {
                return {};
            }
        }
        else if (Eat(":"))
        {
            do
            {
                param.m_Bounds.push_back(ParsePath());
                if (m_Stopped)
                {
                    return {};
                }
                const auto& bound = param.m_Bounds.back();
                if (FnInterfaceName(bound) && At("("))
                {
                    // R4d d3 slice 2 (spec grammar fn_interface): `Fn(A, B): R`.
                    Mark(Take(), SyntaxLayout::Role::List);
                    std::vector<Type> inputs;
                    if (!At(")"))
                    {
                        do
                        {
                            inputs.push_back(ParseType());
                            if (m_Stopped)
                            {
                                return {};
                            }
                        } while (Eat(",") && !At(")"));
                    }
                    Need(")");
                    auto result = ParseCallableResult(FailsOwner::Callable);
                    if (m_Stopped)
                    {
                        return {};
                    }
                    bool lending = false;
                    if (Eat("from"))
                    {
                        const auto k_Src = ParseIdentifier();
                        if (m_Stopped)
                        {
                            return {};
                        }
                        if (k_Src.m_Text != "self")
                        {
                            FailRule(DiagnosticRules::k_BorrowInvalidInput, k_Src.m_Span,
                                     "a callable bound 'from' clause only names `self`", "declare-source",
                                     "Write `from self` to tie the returned borrow to the "
                                     "callable.");
                            return {};
                        }
                        lending = true;
                    }
                    param.m_FnBound = Type::FunctionPointer(std::move(inputs), std::move(result), false);
                    param.m_FnBoundLending = lending;
                    param.m_BoundArgs.push_back(nullptr);
                    continue;
                }
                // c7 slice 5 (D737): `T: ops::Mul<f32>` writes interface args.
                param.m_BoundArgs.push_back(At("<") ? ParseTypeArguments() : nullptr);
                if (m_Stopped)
                {
                    return {};
                }
                if (m_LanguageMode == LanguageMode::Beta2026 && At("("))
                {
                    Fail("E0003", "field delegation is not permitted in a generic parameter bound", Peek().m_Span);
                    return {};
                }
            } while (Eat("+"));
        }
        // R4c c7: `Rhs = Self` default (spec grammar generic_param); interfaces
        // only.
        if (!k_Constant && Eat("="))
        {
            param.m_DefaultType = ParseType();
            if (m_Stopped)
            {
                return {};
            }
        }
        params.push_back(std::move(param));
    } while (Eat(",") && !At(">"));
    m_TypeParameterNames = k_OuterNames;
    CloseAngle();
    if (m_Stopped)
    {
        return {};
    }
    return params;
}

auto Parser::TypeArgumentsFollow() const -> bool
{
    if (m_TypeRemainder || !At("<"))
    {
        return false;
    }
    if (m_Verdicts.empty())
    {
        m_Verdicts.assign(m_Tokens.size(), 0);
    }
    if (!m_Verdicts[m_Position])
    {
        ScanTypeArguments(m_Position);
    }
    return m_Verdicts[m_Position] == 1;
}

void Parser::ScanTypeArguments(size_t from) const
{
    struct Open
    {
        size_t m_At;
        long long m_Height, m_Parens;
    };
    std::deque<Open> open;
    long long height = 0;
    long long parens = 0;
    const auto k_FailAll = [&]
    {
        for (const auto& o : open)
        {
            m_Verdicts[o.m_At] = 2;
        }
        open.clear();
    };
    for (size_t i = from; i < m_Tokens.size(); ++i)
    {
        const auto& t = m_Tokens[i];
        const auto& x = t.m_Text;
        const auto& before = i > from ? m_Tokens[i - 1].m_Text : std::string();
        if (t.m_Kind == Token::Kind::End)
        {
            k_FailAll();
            m_Scanned += i - from + 1;
            return;
        }
        if (x == "<")
        {
            open.push_back({i, height, parens});
            ++height;
        }
        else if (!x.empty() && x.front() == '>')
        {
            // `>>` closes two lists; `>=` / `>>=` never end a type-argument list.
            if (x.find_first_not_of('>') != std::string::npos)
            {
                k_FailAll();
            }
            else
            {
                // A `>` inside parentheses opened after a candidate ends that
                // candidate.
                while (!open.empty() && open.front().m_Parens < parens)
                {
                    m_Verdicts[open.front().m_At] = 2;
                    open.pop_front();
                }
                height -= static_cast<long long>(x.size());
                while (!open.empty() && open.back().m_Height >= height)
                {
                    const auto& o = open.back();
                    bool closes = o.m_Height == height;
                    if (closes)
                    {
                        const auto& next = m_Tokens[i + 1].m_Text;
                        // D-C369 (H6.1b): `f<u32>` as a value ends at `;` `,` `)` `]`
                        // (no comparison does: `a < b > ;` is no expression).
                        // FR-47 / FR-52: also at `}` (`{ value: keep<T> }`, `{ keep<T> }`).
                        closes = next == "(" || next == "." || next == "::" || next == "{" || next == "}" ||
                                 next == ";" || next == "," || next == ")" || next == "]";
                    }
                    m_Verdicts[o.m_At] = closes ? 1 : 2;
                    open.pop_back();
                }
            }
        }
        else if (x == "(")
        {
            // Only a parenthesized type: never a call such as `f(b)`.
            // R4d d2: `fn(` opens a function pointer type's parameters.
            // L2.1: `: (` opens a tuple return type (`fn(): (i32, i32)`).
            // Only `own Fn(..)` is unambiguous. Even `&Fn(x)` can be a borrowed
            // call between two comparisons: `f(a < b, &Fn(x), c > (d))`.
            const bool k_OwnedCallback = i >= from + 2 && m_Tokens[i - 2].m_Text == "own" && FnInterfaceName(before);
            if (before != "<" && before != "," && before != "(" && before != "&" && before != "mut" &&
                before != "own" && before != "fn" && before != ":" && before != "fails" && !k_OwnedCallback)
            {
                k_FailAll();
            }
            else
            {
                ++parens;
            }
        }
        else if (x == ")")
        {
            // A `)` that closes nothing opened after a candidate ends that candidate.
            while (!open.empty() && open.back().m_Parens >= parens)
            {
                m_Verdicts[open.back().m_At] = 2;
                open.pop_back();
            }
            --parens;
        }
        else if (x == "-")
        {
            if ((before != "<" && before != ",") || m_Tokens[i + 1].m_Kind != Token::Kind::Number)
            {
                k_FailAll();
            }
        }
        else if (x == "*")
        {
            // H2.3a: a postfix pointer (`size_of<u8*>()`, `T*?`), never `b * c`: the
            // next token must end or continue a type, not start an operand.
            const auto& next = m_Tokens[i + 1].m_Text;
            if (!(next == ">" || next == ">>" || next == "," || next == "*" || next == "?" || next == "[" ||
                  next == ")" || next == "fails"))
            {
                k_FailAll();
            }
        }
        else if (t.m_Kind == Token::Kind::Word)
        {
            const bool k_Pointee =
                x == "const" && (before == "<" || before == "," || before == "(" || before == ":" || before == "fails");
            // R4d d2: `fn(A): R` in a type argument (`size_of<fn(i32): i32>()`).
            // H9.2: `extern C fn(A): R` too (`lib.symbol<extern C fn(c_int):
            // c_int>(..)`).
            const bool k_TypeStart =
                before == "<" || before == "," || before == "(" || before == "&" || before == ":" || before == "fails";
            const bool k_CFunction =
                i >= 2 && Agni::ParseAbi(before) && m_Tokens[i - 2].m_Text == "extern"; // H6.1: any ABI
            const bool k_FunctionType = x == "fn" && m_Tokens[i + 1].m_Text == "(" && (k_TypeStart || k_CFunction);
            const bool k_ExternType = x == "extern" && Agni::ParseAbi(m_Tokens[i + 1].m_Text) && k_TypeStart;
            if (ReservedWord(x) && x != "mut" && x != "own" && x != "fails" && !k_Pointee && !k_FunctionType &&
                !k_ExternType)
            {
                k_FailAll();
            }
        }
        else if ((x == "+" && parens > 0 && i + 2 < m_Tokens.size() && m_Tokens[i + 1].m_Text == "Share" &&
                  m_Tokens[i + 2].m_Text == ")") ||
                 (x == ":" && before == ")" && parens >= 0) ||
                 (x == "..." && parens > 0 && (before == "," || before == "(")) ||
                 (x == "." && m_Tokens[i + 1].m_Kind == Token::Kind::Word &&
                  ((before == "Self" ||
                    std::ranges::find(m_TypeParameterNames, before) != m_TypeParameterNames.end()) ||
                   (m_Tokens[i + 1].m_Text == "Op" && i >= from + 3 && m_Tokens[i - 1].m_Kind == Token::Kind::Word &&
                    m_Tokens[i - 2].m_Text == "." &&
                    (m_Tokens[i - 3].m_Text == "Self" ||
                     std::ranges::find(m_TypeParameterNames, m_Tokens[i - 3].m_Text) != m_TypeParameterNames.end())))))
        {
            // R4d d2: a function pointer type's `): R` result. H9.2: a C variadic
            // pointer type's `...` (`extern C fn(A, ...)`). RF2.d.6 (F-045): `B.Cl`
            // an associated type of a type parameter (`ArrayList<B.Cl?>.new()`).
            // L10.10 (D1138): `H.m.Op` / `Self.m.Op` async operation associated type.
        }
        else if (t.m_Kind != Token::Kind::Number && t.m_Kind != Token::Kind::Char && x != "::" && x != "," &&
                 x != "&" && x != "?" && x != "[" && x != "]")
        {
            k_FailAll();
        }
        if (open.empty())
        {
            m_Scanned += i - from + 1;
            return;
        }
    }
    k_FailAll();
    m_Scanned += m_Tokens.size() - from;
}

auto Parser::AbiWord(const std::string& keyword, const Token& word) -> Agni::Abi
{
    if (word.m_Kind == Token::Kind::Word)
    {
        if (const auto k_Abi = Agni::ParseAbi(word.m_Text))
        {
            return *k_Abi;
        }
        if (word.m_Text == "stdcall" || word.m_Text == "fastcall" || word.m_Text == "thiscall" ||
            word.m_Text == "cdecl")
        {
            const std::string k_Note = "`" + word.m_Text +
                                       "` is a 32-bit x86 convention; on x86-64 this is C: "
                                       "write `" +
                                       keyword + " C`";
            FailNote("E0608", "unsupported calling convention '" + word.m_Text + "'", word.m_Span, k_Note.c_str());
            return Agni::Abi::C;
        }
        if (word.m_Text == "interrupt")
        {
            Fail("E0608", "calling convention 'interrupt' is not implemented yet", word.m_Span);
            return Agni::Abi::C;
        }
    }
    Fail("E0608", "unsupported calling convention '" + word.m_Text + "'; known: C, sysv64, win64, efiapi, vectorcall",
         word.m_Span);
    return Agni::Abi::C;
}

auto Parser::ParseCallableResult(FailsOwner owner) -> Type
{
    if (m_Stopped || !Eat(":"))
    {
        return Type{"void"};
    }
    auto result = ParseType(FailsOwner::Enclosing);
    if (m_Stopped)
    {
        return Type{""};
    }
    if (owner == FailsOwner::Callable && Eat("fails"))
    {
        auto error = ParseType();
        if (m_Stopped)
        {
            return Type{""};
        }
        result = Type::Result(std::move(result), std::move(error));
    }
    return result;
}

auto Parser::ParseTypeAtom(FailsOwner owner) -> Type
{
    if (m_Stopped)
    {
        return Type{""};
    }
    if (Eat("("))
    {
        // D591: `x as (u8*)` parses the pointer suffix; the checker refuses the
        // cast.
        const CastTypeScope k_Scope(*this, false);
        if (At(")"))
        {
            Fail("E0003", "empty tuple type '()' does not exist; use 'void'", Peek().m_Span);
            return Type{""};
        }
        const auto k_RejectNamedElement = [&]
        {
            if (Peek().m_Kind == Token::Kind::Word && !ReservedWord(Peek().m_Text) &&
                m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == ":")
            {
                FailNote("E0003", "tuple elements cannot be named", Peek().m_Span, "use a struct for named fields");
            }
        };
        k_RejectNamedElement();
        if (m_Stopped)
        {
            return Type{""};
        }
        auto first = ParseType();
        if (m_Stopped)
        {
            return Type{""};
        }
        if (Eat("+"))
        {
            const Span k_PlusSpan = m_Tokens[m_Position - 1].m_Span;
            if (first.m_ShareQualified)
            {
                Fail("E0003", "only a single '+ Share' marker is supported on shared interface references", k_PlusSpan);
                return Type{""};
            }
            if (first.m_Form == Type::Form::Named && first.m_Name == "Share")
            {
                Fail("E0003", "write the interface before '+ Share', e.g. '&(Interface + Share)'", k_PlusSpan);
                return Type{""};
            }
            if (first.FnInterface() || first.m_Form != Type::Form::Named)
            {
                Fail("E0003", "'+ Share' can only qualify an interface name directly under '&'", k_PlusSpan);
                return Type{""};
            }
            const std::string k_Marker = ParsePath();
            if (m_Stopped)
            {
                return Type{""};
            }
            if (k_Marker != "Share")
            {
                Fail("E0003", "only '+ Share' is supported on shared interface references, found '" + k_Marker + "'",
                     k_PlusSpan);
                return Type{""};
            }
            if (At("+"))
            {
                Fail("E0003", "only a single '+ Share' marker is supported on shared interface references",
                     Peek().m_Span);
                return Type{""};
            }
            Need(")");
            if (m_Stopped)
            {
                return Type{""};
            }
            first.m_ShareQualified = true;
            return first;
        }
        if (Eat(","))
        {
            if (At(")"))
            {
                Fail("E0003", "tuples require at least 2 elements (no 1-tuples)", Peek().m_Span);
                return Type{""};
            }
            std::vector<Type> elements;
            elements.push_back(std::move(first));
            while (!At(")"))
            {
                k_RejectNamedElement();
                if (m_Stopped)
                {
                    return Type{""};
                }
                elements.push_back(ParseType());
                if (m_Stopped)
                {
                    return Type{""};
                }
                if (!Eat(","))
                {
                    break;
                }
            }
            Need(")");
            if (m_Stopped)
            {
                return Type{""};
            }
            return Type::Tuple(std::move(elements));
        }
        Need(")");
        if (m_Stopped)
        {
            return Type{""};
        }
        return first;
    }
    bool cAbi = false;
    Agni::Abi abi = Agni::Abi::C;
    if (At("extern"))
    {
        // R6a.7: `extern C fn(A): R`, a C-convention code pointer; H6.1: any ABI
        // name.
        Take();
        abi = AbiWord("extern", Take());
        if (m_Stopped)
        {
            return Type{""};
        }
        if (!At("fn"))
        {
            Fail("E0003", std::string("expected 'fn' after 'extern ") + Agni::AbiName(abi) + "' in a type",
                 Peek().m_Span);
            return Type{""};
        }
        cAbi = true;
    }
    if (At("fn"))
    {
        // R4d d2 (spec 11 Function pointers): `fn(A, B): R`; the result binds the
        // rest of the type (`fn(): i32?` returns `i32?`): parenthesize to suffix
        // the pointer.
        Take();
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return Type{""};
        }
        Mark(k_Lparen, SyntaxLayout::Role::List);
        std::vector<Type> params;
        bool variadic = false;
        if (!At(")"))
        {
            do
            {
                if (At("..."))
                {
                    // H9.1a (D-C78): `extern C fn(A, ...)`, call-only (dlsym'd
                    // variadics).
                    const auto k_Dots = Take();
                    if (!cAbi || abi != Agni::Abi::C)
                    {
                        Fail("E0871", "`...` is only allowed in an `extern C fn(..)` pointer type", k_Dots.m_Span);
                        return Type{""};
                    }
                    if (!At(")"))
                    {
                        Fail("E0871", "`...` must be the last parameter", Peek().m_Span);
                        return Type{""};
                    }
                    variadic = true;
                    break;
                }
                params.push_back(ParseType());
                if (m_Stopped)
                {
                    return Type{""};
                }
            } while (Eat(",") && !At(")"));
        }
        Need(")");
        if (m_Stopped)
        {
            return Type{""};
        }
        if (At("[") || At("?") || At("*"))
        {
            // D743: a suffix after `fn(..)` never applies to the pointer itself, with
            // or without a result (`fn(): i32[2]` returns `i32[2]`).
            Fail("E0003",
                 "parenthesize a function pointer type before a suffix: write "
                 "'(fn(..))[N]'",
                 Peek().m_Span);
            return Type{""};
        }
        auto res = ParseCallableResult(owner);
        if (m_Stopped)
        {
            return Type{""};
        }
        return Type::FunctionPointer(std::move(params), std::move(res), cAbi, variadic, abi);
    }
    const auto k_PathStart = Peek().m_Span.m_Start;
    if (FnInterfaceName(Peek().m_Text) && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "(")
    {
        // R4d d3 slice 3 (D748): `Fn(A): R` as a type (the referent of `&Fn(A):
        // R`).
        const std::string k_Kind = Take().m_Text;
        const auto k_Lparen = Need("(");
        if (m_Stopped)
        {
            return Type{""};
        }
        Mark(k_Lparen, SyntaxLayout::Role::List);
        std::vector<Type> params;
        if (!At(")"))
        {
            do
            {
                params.push_back(ParseType());
                if (m_Stopped)
                {
                    return Type{""};
                }
            } while (Eat(",") && !At(")"));
        }
        Need(")");
        Type res = ParseCallableResult(owner);
        if (m_Stopped)
        {
            return Type{""};
        }
        bool transfer = false;
        if (Eat("+"))
        {
            const Span k_PlusSpan = m_Tokens[m_Position - 1].m_Span;
            const std::string k_Marker = ParsePath();
            if (m_Stopped)
            {
                return Type{""};
            }
            if (k_Marker != "Transfer")
            {
                Fail("E0102", "expected 'Transfer' after '+' in callable type", k_PlusSpan);
                return Type{""};
            }
            transfer = true;
        }
        return Type::FnInterfaceType(k_Kind, std::move(params), std::move(res), transfer);
    }
    size_t qualifiers = 0;
    auto name = ParsePath(&qualifiers);
    if (m_Stopped)
    {
        return Type{""};
    }
    if (m_Layout)
    {
        m_Layout->m_TypePaths.push_back({k_PathStart, m_Tokens[m_Position - 1].m_Span.m_End});
    }
    // R4c c2 (spec 11): `Self.Name` (or `T.Name` for a type parameter) names an
    // associated type. Stop before `.{` so `self: &mut T.{...}` leaves `.{` for
    // the receiver-view parser. L10.10 (D1138): `<H: Handler>` async method
    // operation associated type `H.m.Op` / `Self.m.Op`.
    const bool k_RvBrace = At(".") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "{";
    if (m_LanguageMode != LanguageMode::Beta2026 && !k_RvBrace && At(".") && qualifiers == 0 &&
        (name == "Self" || std::ranges::find(m_TypeParameterNames, name) != m_TypeParameterNames.end()))
    {
        Take();
        name += '.' + ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return Type{""};
        }
        if (At(".") && m_Position + 1 < m_Tokens.size() && m_Tokens[m_Position + 1].m_Text == "Op")
        {
            Take();
            name += '.' + ParseIdentifier().m_Text;
            if (m_Stopped)
            {
                return Type{""};
            }
        }
    }
    if (At(".") && !k_RvBrace)
    {
        Fail("E0003",
             m_LanguageMode == LanguageMode::Beta2026 ? "associated and module-qualified types use '::', not '.'"
                                                      : "module-qualified types use '::', not '.'",
             Peek().m_Span);
        return Type{""};
    }
    if (name == "Result")
    {
        const auto k_Langle = Need("<");
        if (m_Stopped)
        {
            return Type{""};
        }
        Mark(k_Langle, SyntaxLayout::Role::AngleOpen);
        auto value = ParseType();
        Need(",");
        auto error = ParseType();
        CloseAngle();
        if (m_Stopped)
        {
            return Type{""};
        }
        return Type::Result(std::move(value), std::move(error));
    }
    if (name == "Slice" || name == "SliceMut")
    {
        // Compiler-known views: internally a shared or mutable reference to an
        // unsized array.
        const auto k_Langle = Need("<");
        if (m_Stopped)
        {
            return Type{""};
        }
        Mark(k_Langle, SyntaxLayout::Role::AngleOpen);
        auto element = ParseType();
        CloseAngle();
        if (m_Stopped)
        {
            return Type{""};
        }
        return Type::Compose(name == "Slice" ? Type::Form::SharedReference : Type::Form::MutableReference,
                             Type::Array(std::move(element), Type::k_Unsized));
    }
    Type result{name};
    const bool k_PrimitiveCast =
        m_InCastType &&
        (name == "i8" || name == "i16" || name == "i32" || name == "i64" || name == "i128" || name == "u8" ||
         name == "u16" || name == "u32" || name == "u64" || name == "u128" || name == "isize" || name == "usize" ||
         name == "f32" || name == "f64" || name == "bool" || name == "char" || name == "void" || name == "never");
    if (At("<") && !k_PrimitiveCast)
    {
        result.m_Args = ParseTypeArguments();
        if (m_Stopped)
        {
            return Type{""};
        }
    }
    return result;
}

auto Parser::ParseType(FailsOwner owner) -> Type
{
    const Guard k_Guard(*this);
    if (!k_Guard)
    {
        return Type{""};
    }
    auto result = ParseTypeHead(owner);
    if (m_Stopped)
    {
        return Type{""};
    }
    if (m_SpelledConstPointer && At("?"))
    {
        Fail("E0003", "parenthesize a const pointer before '?': write '(const T*)?'", Peek().m_Span);
        return Type{""};
    }
    if (Eat("?"))
    {
        MarkPrevious(SyntaxLayout::Role::Suffix);
        result = Type::Compose(Type::Form::Optional, std::move(result));
    }
    if (At("?") || At("??"))
    {
        Fail("E0003", "repeated optional suffixes are forbidden", Peek().m_Span);
        return Type{""};
    }
    if ((At("*") && !m_InCastType) || At("["))
    {
        Fail("E0003", "parenthesize an optional before applying a pointer or array suffix", Peek().m_Span);
        return Type{""};
    }
    if (At("<") && !m_InCastType)
    {
        Fail("E0901", "generic types are not implemented", Peek().m_Span);
        return Type{""};
    }
    return result;
}

void Parser::ParseSignature(Function& f)
{
    if (m_Stopped)
    {
        return;
    }
    std::string sealedOwnerName;
    const std::vector<std::string>* implicitOwnerNames = nullptr;
    if (!f.m_Closure)
    {
        std::string owner = f.m_Name.starts_with("$drop.") ? f.m_Name.substr(6) : f.m_Name;
        const auto k_Dot = owner.find('.');
        owner = k_Dot == std::string::npos ? std::string() : owner.substr(0, k_Dot);
        if (!owner.empty())
        {
            implicitOwnerNames = OwnerParams(owner);
            if (!implicitOwnerNames && !f.m_ConformanceStatement &&
                (!f.m_ConformanceQualifier || !f.m_OwnerBounds.empty()) && f.m_DestructorTarget.empty() &&
                (owner == "Slice" || owner == "SliceMut" || owner == "Option" || owner == "Result"))
            {
                sealedOwnerName = owner;
            }
        }
    }
    // Closure annotations are inside the enclosing type scope, including
    // projections.
    if (!f.m_Closure)
    {
        m_TypeParameterNames.clear();
    }
    if (implicitOwnerNames)
    {
        m_TypeParameterNames.insert(m_TypeParameterNames.end(), implicitOwnerNames->begin(), implicitOwnerNames->end());
    }
    else if (!sealedOwnerName.empty())
    {
        m_TypeParameterNames.push_back("T");
        if (sealedOwnerName == "Result")
        {
            m_TypeParameterNames.push_back("E");
        }
    }
    f.m_Generics = ParseGenericParams();
    if (m_Stopped)
    {
        return;
    }
    m_EnclosingGenerics.clear();
    if (!sealedOwnerName.empty())
    {
        if (!f.m_OwnerBounds.empty())
        {
            m_EnclosingGenerics = f.m_OwnerBounds;
        }
        else
        {
            GenericParam t;
            t.m_Name = "T";
            t.m_Span = f.m_Span;
            m_EnclosingGenerics.push_back(std::move(t));
            if (sealedOwnerName == "Result")
            {
                GenericParam e;
                e.m_Name = "E";
                e.m_Span = f.m_Span;
                m_EnclosingGenerics.push_back(std::move(e));
            }
        }
    }
    m_EnclosingGenerics.insert(m_EnclosingGenerics.end(), f.m_Generics.begin(), f.m_Generics.end());
    if (!f.m_Closure)
    {
        m_TypeParameterNames.clear();
    }
    for (const auto& g : f.m_Generics)
    {
        m_TypeParameterNames.push_back(g.m_Name);
    }
    // RF2.d.2 (F-030): a method's implicit owner params (`fn Core.get(..):
    // &B.Device`).
    if (implicitOwnerNames)
    {
        m_TypeParameterNames.insert(m_TypeParameterNames.end(), implicitOwnerNames->begin(), implicitOwnerNames->end());
    }
    else if (!sealedOwnerName.empty())
    {
        m_TypeParameterNames.push_back("T");
        if (sealedOwnerName == "Result")
        {
            m_TypeParameterNames.push_back("E");
        }
    }
    const auto k_Lparen = Need("(");
    if (m_Stopped)
    {
        return;
    }
    Mark(k_Lparen, SyntaxLayout::Role::List);
    if (!At(")"))
    {
        do
        {
            if (At("..."))
            {
                // H9.1a (spec 14, D-C65): `...` ends an `extern C fn` import's
                // parameters; Agni defines no variadic C functions (va_list deferred,
                // E0871).
                const auto k_Dots = Take();
                if (f.m_CAbi != Function::CAbi::Extern)
                {
                    Fail("E0871",
                         "`...` is only allowed on an `extern C fn` import (Agni defines "
                         "no C variadic functions; take a `params name: Slice<T>` or a "
                         "`Slice` parameter instead)",
                         k_Dots.m_Span);
                    return;
                }
                f.m_CVariadic = true;
                if (!At(")"))
                {
                    Fail("E0871", "`...` must be the last parameter", Peek().m_Span);
                    return;
                }
                break;
            }
            // R5.8a (D615): `params` is contextual: a keyword only before a parameter
            // name.
            const bool k_Variadic = At("params") && m_Position + 1 < m_Tokens.size() && !m_TypeRemainder &&
                                    m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word &&
                                    !ReservedWord(m_Tokens[m_Position + 1].m_Text);
            if (!f.m_Parameters.empty() && f.m_Parameters.back().m_Params)
            {
                Fail("E0124", "a `params` parameter must be the last parameter", f.m_Parameters.back().m_Span);
                return;
            }
            if (k_Variadic)
            {
                Take();
            }
            // L10.4: `pin` is contextual before `var` or a parameter name (`pin
            // self`, `pin slot`, `pin var slot`, `var pin slot`); a bare `pin: T` /
            // `var pin: T` keeps `pin` as a valid parameter identifier.
            const auto k_IsPinModStart = [&](bool allowVar) -> bool
            {
                if (!At("pin") || m_TypeRemainder || m_Position + 1 >= m_Tokens.size())
                {
                    return false;
                }
                const auto& next = m_Tokens[m_Position + 1];
                if (next.m_Kind == Token::Kind::Word && !ReservedWord(next.m_Text))
                {
                    return true;
                }
                if (allowVar && next.m_Text == "var" && m_Position + 2 < m_Tokens.size() &&
                    m_Tokens[m_Position + 2].m_Kind == Token::Kind::Word &&
                    !ReservedWord(m_Tokens[m_Position + 2].m_Text))
                {
                    return true;
                }
                return false;
            };
            bool pinning = false;
            std::optional<Span> pinSpan;
            if (k_IsPinModStart(true))
            {
                pinning = true;
                pinSpan = Take().m_Span;
                if (k_IsPinModStart(true))
                {
                    const Token k_Dup = Take();
                    Fail("E0003", "duplicate `pin` parameter modifier", k_Dup.m_Span);
                    return;
                }
            }
            const bool k_Mut = Eat("var");
            if (At("pin") && !m_TypeRemainder && m_Position + 1 < m_Tokens.size() &&
                m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word && !ReservedWord(m_Tokens[m_Position + 1].m_Text))
            {
                const Token k_Tok = Take();
                if (pinning)
                {
                    Fail("E0003", "duplicate `pin` parameter modifier", k_Tok.m_Span);
                    return;
                }
                pinning = true;
                pinSpan = k_Tok.m_Span;
                if (k_IsPinModStart(false))
                {
                    const Token k_Dup = Take();
                    Fail("E0003", "duplicate `pin` parameter modifier", k_Dup.m_Span);
                    return;
                }
            }
            if (pinning && At("params") && m_Position + 1 < m_Tokens.size() &&
                m_Tokens[m_Position + 1].m_Kind == Token::Kind::Word && !ReservedWord(m_Tokens[m_Position + 1].m_Text))
            {
                Fail("E0003", "`pin` cannot be combined with `params`", Peek().m_Span);
                return;
            }
            const auto k_Name = ParseIdentifier();
            if (m_Stopped)
            {
                return;
            }
            Type ty{""};
            if (f.m_Closure && !At(":"))
            {
                // L7.3: closure parameter type may be omitted and filled from immediate
                // context in the checker.
            }
            else
            {
                Need(":");
                ty = ParseType();
                if (m_Stopped)
                {
                    return;
                }
            }
            if (!f.m_Closure && f.m_CAbi == Function::CAbi::None && ty.FnInterface())
            {
                // L7.3 (D4.1): bare `f: FnMut(A): R` / `Fn` / `FnOnce` desugars to an
                // anonymous callable generic bound appended after explicit type params.
                GenericParam gp;
                gp.m_Name = "$Fn" + std::to_string(f.m_Generics.size());
                gp.m_Span = k_Name.m_Span;
                std::string kind = ty.m_Name.Str();
                if (const auto k_Paren = kind.find('('); k_Paren != std::string::npos)
                {
                    kind.resize(k_Paren);
                }
                gp.m_Bounds.push_back(std::move(kind));
                gp.m_BoundArgs.push_back(nullptr);
                gp.m_FnBound = Type::FunctionPointer(*ty.m_Params, *ty.m_Element, false);
                if (Eat("from"))
                {
                    const auto k_Src = ParseIdentifier();
                    if (m_Stopped)
                    {
                        return;
                    }
                    if (k_Src.m_Text != "self")
                    {
                        FailRule(DiagnosticRules::k_BorrowInvalidInput, k_Src.m_Span,
                                 "a callable bound 'from' clause only names `self`", "declare-source",
                                 "Write `from self` to tie the returned borrow to the "
                                 "callable.");
                        return;
                    }
                    gp.m_FnBoundLending = true;
                }
                f.m_Generics.push_back(std::move(gp));
                m_EnclosingGenerics.push_back(f.m_Generics.back());
                m_TypeParameterNames.push_back(f.m_Generics.back().m_Name);
                ty = Type{f.m_Generics.back().m_Name};
            }
            if (!ty.m_Name.Empty() && At(".") && m_Position + 1 < m_Tokens.size() &&
                m_Tokens[m_Position + 1].m_Text == "{")
            {
                if (!f.m_Parameters.empty() || k_Name.m_Text != "self")
                {
                    Fail("E0102",
                         "a field-scoped receiver view `.{..}` is only allowed on the "
                         "`self` parameter",
                         Peek().m_Span);
                    return;
                }
                if (!ty.Reference())
                {
                    Fail("E0201",
                         "a field-scoped receiver view `.{..}` requires `self: &T` or "
                         "`self: &mut T`",
                         Peek().m_Span);
                    return;
                }
                if (f.m_ReceiverViewWritten)
                {
                    Fail("E0003", "duplicate receiver view", Peek().m_Span);
                    return;
                }
                const size_t k_RvStart = Take().m_Span.m_Start; // '.'
                const Token k_Open = Need("{");
                if (m_Stopped)
                {
                    return;
                }
                Mark(k_Open, SyntaxLayout::Role::List);
                f.m_ReceiverViewWritten = true;
                f.m_ReceiverViewSpan = {k_RvStart, k_Open.m_Span.m_End};
                if (!At("}"))
                {
                    do
                    {
                        bool explicitShared = false;
                        bool explicitMut = false;
                        if (Eat("&"))
                        {
                            MarkPrevious(SyntaxLayout::Role::Prefix);
                            explicitShared = true;
                        }
                        else if (Eat("mut"))
                        {
                            explicitMut = true;
                        }
                        if (ty.m_Form == Type::Form::SharedReference && explicitMut)
                        {
                            Fail("E0201",
                                 "cannot request exclusive field access in a shared "
                                 "'&T.{...}' receiver view",
                                 m_Tokens[m_Position - 1].m_Span);
                            return;
                        }
                        std::string entry =
                            (ty.m_Form == Type::Form::MutableReference && !explicitShared) ? "mut:" : "&:";
                        entry += ParseIdentifier().m_Text;
                        if (m_Stopped)
                        {
                            return;
                        }
                        while (Eat("."))
                        {
                            entry += '.';
                            entry += ParseIdentifier().m_Text;
                            if (m_Stopped)
                            {
                                return;
                            }
                        }
                        f.m_ReceiverViewEntries.push_back(std::move(entry));
                    } while (Eat(",") && !At("}"));
                }
                const Token k_Close = Need("}");
                if (m_Stopped)
                {
                    return;
                }
                f.m_ReceiverViewSpan.m_End = k_Close.m_Span.m_End;
            }
            if (k_Variadic && !(ty.Slice() && ty.m_Form == Type::Form::SharedReference))
            {
                Fail("E0124",
                     ty.Slice() ? "a `params` parameter cannot be `SliceMut<T>` (the "
                                  "caller's temp array is invisible; take an explicit "
                                  "`SliceMut<T>` parameter)"
                                : "a `params` parameter must have type `Slice<T>`",
                     k_Name.m_Span);
                return;
            }
            if (pinning)
            {
                if (k_Variadic)
                {
                    Fail("E0003", "`pin` cannot be combined with `params`", *pinSpan);
                    return;
                }
                if (f.m_CAbi != Function::CAbi::None)
                {
                    Fail("E0003", "`pin` parameters are not supported on foreign ABI functions", *pinSpan);
                    return;
                }
                if (!ty.m_Name.Empty() && ty.m_Form != Type::Form::MutableReference)
                {
                    Fail("E0211",
                         "`pin` is only allowed on `&mut` parameters (for example `pin "
                         "self: "
                         "&mut Self`)",
                         *pinSpan);
                    return;
                }
            }
            bool hasDefault = false;
            Span defaultSpan{};
            std::shared_ptr<Expr> defaultExpr;
            if (Eat("="))
            {
                const Span k_EqSpan = m_Tokens[m_Position - 1].m_Span;
                if (m_LanguageMode != LanguageMode::Beta2026)
                {
                    Fail("E0003", "parameter default values require Edition 3 (`--edition 2026`)", k_EqSpan);
                    return;
                }
                if (f.m_Closure)
                {
                    Fail("E0003", "closures cannot declare parameter defaults", k_EqSpan);
                    return;
                }
                if (f.m_CAbi != Function::CAbi::None)
                {
                    Fail("E0003", "foreign ABI functions cannot declare parameter defaults", k_EqSpan);
                    return;
                }
                if (k_Name.m_Text == "self")
                {
                    Fail("E0003", "the 'self' receiver cannot declare a default value", k_EqSpan);
                    return;
                }
                if (k_Variadic)
                {
                    Fail("E0003", "a `params` parameter cannot declare a default value", k_EqSpan);
                    return;
                }
                if (std::ranges::any_of(f.m_Parameters,
                                        [](const Parameter& earlier)
                                        {
                                            return earlier.m_Params;
                                        }))
                {
                    Fail("E0124", "a `params` parameter must be the last parameter", k_EqSpan);
                    return;
                }
                const auto k_SkipToParamEnd = [&]
                {
                    size_t paren = 0;
                    size_t brace = 0;
                    size_t bracket = 0;
                    while (Peek().m_Kind != Token::Kind::End)
                    {
                        const auto& text = Peek().m_Text;
                        if (paren == 0 && brace == 0 && bracket == 0 && (text == "," || text == ")"))
                        {
                            break;
                        }
                        if (text == "(")
                        {
                            ++paren;
                        }
                        else if (text == ")")
                        {
                            if (paren > 0)
                            {
                                --paren;
                            }
                        }
                        else if (text == "{")
                        {
                            ++brace;
                        }
                        else if (text == "}")
                        {
                            if (brace > 0)
                            {
                                --brace;
                            }
                            else
                            {
                                break;
                            }
                        }
                        else if (text == "[")
                        {
                            ++bracket;
                        }
                        else if (text == "]")
                        {
                            if (bracket > 0)
                            {
                                --bracket;
                            }
                        }
                        Take();
                    }
                };
                constexpr const char* k_DefaultErr =
                    "parameter defaults must be a literal, signed numeric literal, 'null', named constant, or "
                    "payload-free enum variant";
                E parsedDefault;
                {
                    const AstArenaPauseGuard k_Pause;
                    const auto& tok = Peek();
                    if (tok.m_Kind == Token::Kind::Number)
                    {
                        const Token k_Num = Take();
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Integer;
                        parsedDefault->m_Literal = Expr::Literal::Number;
                        parsedDefault->m_Text = k_Num.m_Text;
                        parsedDefault->m_Span = k_Num.m_Span;
                    }
                    else if (tok.m_Kind == Token::Kind::FloatNumber)
                    {
                        const Token k_Num = Take();
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Float;
                        parsedDefault->m_Text = k_Num.m_Text;
                        parsedDefault->m_Span = k_Num.m_Span;
                    }
                    else if (tok.m_Text == "true" || tok.m_Text == "false")
                    {
                        const Token k_Bool = Take();
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Boolean;
                        parsedDefault->m_Text = k_Bool.m_Text;
                        parsedDefault->m_Span = k_Bool.m_Span;
                    }
                    else if (tok.m_Text == "null")
                    {
                        const Token k_Null = Take();
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Null;
                        parsedDefault->m_Text = k_Null.m_Text;
                        parsedDefault->m_Span = k_Null.m_Span;
                    }
                    else if (tok.m_Kind == Token::Kind::Char)
                    {
                        const Token k_Ch = Take();
                        size_t at = k_Ch.m_Span.m_Start;
                        uint32_t ch = 0;
                        if (!TryScanCharLiteral(m_Source, at, ch))
                        {
                            m_Stopped = true;
                            k_SkipToParamEnd();
                            return;
                        }
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Integer;
                        parsedDefault->m_Literal = (!k_Ch.m_Text.empty() && k_Ch.m_Text.front() == 'b')
                                                       ? Expr::Literal::Byte
                                                       : Expr::Literal::Char;
                        parsedDefault->m_Text = std::to_string(ch);
                        parsedDefault->m_Span = k_Ch.m_Span;
                    }
                    else if (tok.m_Kind == Token::Kind::Text && !tok.m_Text.empty() &&
                             (tok.m_Text.front() == '"' || tok.m_Text.front() == 'c' || tok.m_Text.front() == 'w' ||
                              tok.m_Text.front() == 'b'))
                    {
                        const Token k_Str = Take();
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Integer;
                        bool decoded = false;
                        if (k_Str.m_Text.front() == 'c' || k_Str.m_Text.front() == 'w')
                        {
                            parsedDefault->m_Literal =
                                k_Str.m_Text.front() == 'c' ? Expr::Literal::CText : Expr::Literal::WText;
                            m_CTextLiterals = true;
                            decoded = TryDecodeCText(m_Source, k_Str, parsedDefault->m_Text);
                        }
                        else if (k_Str.m_Text.front() == 'b')
                        {
                            parsedDefault->m_Literal = Expr::Literal::Bytes;
                            decoded = TryDecodeByteText(m_Source, k_Str, parsedDefault->m_Text);
                        }
                        else
                        {
                            parsedDefault->m_Literal = Expr::Literal::Text;
                            m_TextLiterals = true;
                            decoded = TryDecodeText(m_Source, k_Str, parsedDefault->m_Text);
                        }
                        if (!decoded)
                        {
                            m_Stopped = true;
                            k_SkipToParamEnd();
                            return;
                        }
                        parsedDefault->m_Span = k_Str.m_Span;
                    }
                    else if (tok.m_Text == "-")
                    {
                        const Token k_Minus = Take();
                        Mark(k_Minus, SyntaxLayout::Role::Prefix);
                        const auto& next = Peek();
                        if (next.m_Kind != Token::Kind::Number && next.m_Kind != Token::Kind::FloatNumber)
                        {
                            Fail("E0003", k_DefaultErr, next.m_Span);
                            k_SkipToParamEnd();
                            return;
                        }
                        const Token k_Num = Take();
                        auto operand = MakeExpr();
                        operand->m_Kind =
                            k_Num.m_Kind == Token::Kind::FloatNumber ? Expr::Kind::Float : Expr::Kind::Integer;
                        if (operand->m_Kind == Expr::Kind::Integer)
                        {
                            operand->m_Literal = Expr::Literal::Number;
                        }
                        operand->m_Text = k_Num.m_Text;
                        operand->m_Span = k_Num.m_Span;
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Unary;
                        parsedDefault->m_Text = "-";
                        parsedDefault->m_Span = {k_Minus.m_Span.m_Start, k_Num.m_Span.m_End};
                        parsedDefault->m_Args.push_back(std::move(operand));
                        parsedDefault->m_TreeDepth = 2;
                    }
                    else if (tok.m_Text == ".")
                    {
                        const Token k_Dot = Take();
                        Mark(k_Dot, SyntaxLayout::Role::Prefix);
                        if (Peek().m_Kind != Token::Kind::Word || ReservedWord(Peek().m_Text))
                        {
                            Fail("E0003", k_DefaultErr, Peek().m_Span);
                            k_SkipToParamEnd();
                            return;
                        }
                        const Token k_Variant = ParseIdentifier();
                        if (m_Stopped)
                        {
                            k_SkipToParamEnd();
                            return;
                        }
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Variant;
                        parsedDefault->m_Text = '.' + k_Variant.m_Text;
                        parsedDefault->m_Span = {k_Dot.m_Span.m_Start, k_Variant.m_Span.m_End};
                    }
                    else if (tok.m_Kind == Token::Kind::Word && !ReservedWord(tok.m_Text))
                    {
                        const Token k_First = ParseIdentifier();
                        if (m_Stopped)
                        {
                            k_SkipToParamEnd();
                            return;
                        }
                        parsedDefault = MakeExpr();
                        parsedDefault->m_Kind = Expr::Kind::Name;
                        parsedDefault->m_Text = k_First.m_Text;
                        while (Eat("::"))
                        {
                            if (Peek().m_Kind != Token::Kind::Word || ReservedWord(Peek().m_Text))
                            {
                                Fail("E0003", k_DefaultErr, Peek().m_Span);
                                k_SkipToParamEnd();
                                return;
                            }
                            const Token k_Seg = ParseIdentifier();
                            if (m_Stopped)
                            {
                                k_SkipToParamEnd();
                                return;
                            }
                            parsedDefault->m_Text += '.' + k_Seg.m_Text;
                            ++parsedDefault->m_ModuleSegments;
                            parsedDefault->m_TypeLevelPath = true;
                        }
                        parsedDefault->m_Span = {k_First.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End};
                    }
                    else if (tok.m_Text == "{")
                    {
                        Fail("E0003",
                             std::string(k_DefaultErr) +
                                 "; inline record defaults are not allowed — declare a named typed constant (e.g. "
                                 "'const DEFAULT: T = {};') and pass it as the default",
                             tok.m_Span);
                        k_SkipToParamEnd();
                        return;
                    }
                    else
                    {
                        Fail("E0003", k_DefaultErr, tok.m_Span);
                        k_SkipToParamEnd();
                        return;
                    }
                }
                if (!At(",") && !At(")"))
                {
                    Fail("E0003", k_DefaultErr, Peek().m_Span);
                    k_SkipToParamEnd();
                    return;
                }
                hasDefault = true;
                defaultSpan = {k_EqSpan.m_Start, parsedDefault->m_Span.m_End};
                defaultExpr = ToSharedExpr(std::move(parsedDefault));
            }
            Parameter parsedParam;
            const bool k_DupDiscard = k_Name.m_Text == "_" && std::ranges::any_of(f.m_Parameters,
                                                                                  [](const Parameter& earlier)
                                                                                  {
                                                                                      return earlier.m_Name == "_";
                                                                                  });
            parsedParam.m_Name = k_DupDiscard ? "$discard" + std::to_string(f.m_Parameters.size()) : k_Name.m_Text;
            parsedParam.m_Type = ty;
            parsedParam.m_Span = k_Name.m_Span;
            parsedParam.m_MutableBinding = k_Mut;
            parsedParam.m_Params = k_Variadic;
            parsedParam.m_Pinning = pinning;
            parsedParam.m_HasDefault = hasDefault;
            parsedParam.m_DefaultSpan = defaultSpan;
            parsedParam.m_DefaultExpr = std::move(defaultExpr);
            f.m_Parameters.push_back(std::move(parsedParam));
        } while (Eat(",") && !At(")"));
    }
    Need(")");
    if (m_Stopped)
    {
        return;
    }
    const Parameter* firstDefault = nullptr;
    for (const auto& param : f.m_Parameters)
    {
        if (param.m_HasDefault)
        {
            if (!firstDefault)
            {
                firstDefault = &param;
            }
        }
        else if (firstDefault)
        {
            Fail("E0003",
                 "required parameter '" + param.m_Name + "' cannot follow a parameter with a default value ('" +
                     firstDefault->m_Name + "')",
                 param.m_Span);
            return;
        }
    }
    if (!f.m_DestructorTarget.empty() && (At(":") || At("fails")))
    {
        Fail("E0210", "a destructor has an implicit void result and cannot fail", Peek().m_Span);
        return;
    }
    f.m_InferClosureResult = f.m_Closure && At("=>");
    const bool k_HadExplicitResult = Eat(":");
    if (k_HadExplicitResult)
    {
        f.m_Result = ParseType(FailsOwner::Enclosing);
        if (m_Stopped)
        {
            return;
        }
    }
    if (At("fails"))
    {
        Take();
        auto err = ParseType();
        if (m_Stopped)
        {
            return;
        }
        f.m_Result = Type::Result(std::move(f.m_Result), std::move(err));
    }
    else if (f.m_Closure && !k_HadExplicitResult && !f.m_InferClosureResult)
    {
        // L7.3: `{ ... }` closure without `: R` may fill return type from immediate
        // context, defaulting to `void` when no concrete return type is supplied.
        f.m_Result = Type{""};
    }
    if (Eat("from"))
    {
        if (!f.m_DestructorTarget.empty())
        {
            Fail("E0210", "a destructor cannot declare a returned-borrow source", f.m_Span);
            return;
        }
        f.m_BorrowFrom = ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return;
        }
        // R4b b7: `from self.text` names a field path of a ref struct input.
        while (Eat("."))
        {
            f.m_BorrowFromFields.push_back(ParseIdentifier().m_Text);
            if (m_Stopped)
            {
                return;
            }
        }
        // R4-14 (D949): `from a, b` = the union of the listed inputs' loans.
        while (Eat(","))
        {
            f.m_BorrowFromMore.push_back(ParseIdentifier().m_Text);
            if (m_Stopped)
            {
                return;
            }
            if (!f.m_BorrowFromFields.empty() || At("."))
            {
                FailRule(DiagnosticRules::k_BorrowMixedSourcePath, f.m_Span,
                         "a 'from' field path requires a single source", "declare-source",
                         "Name one field path or list whole borrowed inputs.", f.m_BorrowFrom);
                return;
            }
        }
    }
}

auto Parser::ParseAssociatedType(bool defined) -> AssociatedType
{
    AssociatedType a;
    const auto k_Name = ParseIdentifier();
    if (m_Stopped)
    {
        return a;
    }
    a.m_Name = k_Name.m_Text;
    a.m_Span = k_Name.m_Span;
    if (!defined && Eat(":"))
    {
        // R4-2 (D1013): `type Name: B1 + B2;` = the bounds of a parameter named
        // Name.
        GenericParam bound;
        bound.m_Name = a.m_Name;
        bound.m_Span = k_Name.m_Span;
        do
        {
            bound.m_Bounds.push_back(ParsePath());
            if (m_Stopped)
            {
                return a;
            }
            bound.m_BoundArgs.push_back(At("<") ? ParseTypeArguments() : nullptr);
            if (m_Stopped)
            {
                return a;
            }
        } while (Eat("+"));
        a.m_Bound.push_back(std::move(bound));
    }
    if (defined)
    {
        Need("=");
        a.m_Type = ParseType();
        if (m_Stopped)
        {
            return a;
        }
    }
    a.m_Span.m_End = Need(";").m_Span.m_End;
    return a;
}

void Parser::ParseConformanceList(Module& m, const Type& target, Span targetSpan, bool statement,
                                  const std::vector<TargetPredicate>& conditions, std::optional<size_t> owner,
                                  bool ownerEnumeration, bool allowDelegation)
{
    do
    {
        ConformanceDecl c;
        c.m_Owner = owner;
        c.m_OwnerEnumeration = ownerEnumeration;
        c.m_Target = target;
        c.m_TargetSpan = targetSpan;
        c.m_Statement = statement;
        c.m_TargetConditions = conditions;
        c.m_Span.m_Start = Peek().m_Span.m_Start;
        const bool k_SawUnsafe = Eat("unsafe");
        const bool k_SawNot = Eat("not");
        if (k_SawUnsafe && k_SawNot)
        {
            Fail("E0003",
                 "'impl unsafe not' is invalid; remove 'unsafe' (opting out is "
                 "always safe)",
                 {c.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End});
            return;
        }
        if (k_SawNot && Eat("unsafe"))
        {
            Fail("E0003", "'impl not unsafe' is invalid; write `impl not <Marker>`",
                 {c.m_Span.m_Start, m_Tokens[m_Position - 1].m_Span.m_End});
            return;
        }
        c.m_UnsafeMarker = k_SawUnsafe;
        c.m_Negated = k_SawNot;
        c.m_InterfaceSpan = Peek().m_Span;
        c.m_InterfaceType = ParseType();
        if (m_Stopped)
        {
            return;
        }
        c.m_InterfaceSpan.m_End = m_Tokens[m_Position - 1].m_Span.m_End;
        c.m_Span.m_End = c.m_InterfaceSpan.m_End;
        if (m_LanguageMode == LanguageMode::Beta2026)
        {
            if (At("("))
            {
                if (!allowDelegation)
                {
                    Fail("E0003", "field delegation is only permitted in a struct direct conformance list",
                         Peek().m_Span);
                    return;
                }
                if (c.m_Negated)
                {
                    Fail("E0003", "cannot delegate a negated contract", Peek().m_Span);
                    return;
                }
                const auto k_OpenParen = Take();
                if (At(")"))
                {
                    Fail("E0003", "expected a field name inside delegation parentheses",
                         {k_OpenParen.m_Span.m_Start, Peek().m_Span.m_End});
                    return;
                }
                const auto& tok = Peek();
                if (tok.m_Text == "self")
                {
                    Fail("E0003", "delegation target must be a direct field name, not 'self'", tok.m_Span);
                    return;
                }
                if (tok.m_Kind != Token::Kind::Word || ReservedWord(tok.m_Text))
                {
                    Fail("E0003", "expected a direct field name inside delegation parentheses", tok.m_Span);
                    return;
                }
                const auto k_Field = Take();
                c.m_DelegateField = k_Field.m_Text;
                c.m_DelegateSpan = k_Field.m_Span;
                if (At(","))
                {
                    Fail("E0003", "delegation accepts exactly one direct field name", Peek().m_Span);
                    return;
                }
                if (At(".") || At("::"))
                {
                    Fail("E0003", "delegation target must be a direct field name, not a path", Peek().m_Span);
                    return;
                }
                if (At("(") || At("["))
                {
                    Fail("E0003", "delegation target must be a direct field name, not an expression", Peek().m_Span);
                    return;
                }
                const auto k_CloseParen = Need(")");
                if (m_Stopped)
                {
                    return;
                }
                c.m_Span.m_End = k_CloseParen.m_Span.m_End;
            }
            else if (allowDelegation && At("via"))
            {
                Fail("E0003", "'via' delegation is not supported; write 'Interface(field)'", Peek().m_Span);
                return;
            }
        }
        m.m_Conformances.push_back(std::move(c));
    } while (Eat(","));
}

auto Parser::QualifierFollows() const -> bool
{
    long long angleDepth = 0;
    for (size_t i = m_Position; i < m_Tokens.size(); ++i)
    {
        const auto& x = m_Tokens[i].m_Text;
        if (m_Tokens[i].m_Kind == Token::Kind::End || x == "(" || x == ")" || x == "{" || x == "}" || x == ";" ||
            x == "=")
        {
            return false;
        }
        if (x == "<")
        {
            ++angleDepth;
        }
        else if (!x.empty() && x.front() == '>')
        {
            if (x.find_first_not_of('>') != std::string::npos)
            {
                return false;
            }
            angleDepth -= static_cast<long long>(x.size());
            if (angleDepth < 0)
            {
                return false;
            }
            if (angleDepth == 0)
            {
                return i + 1 < m_Tokens.size() &&
                       (m_Tokens[i + 1].m_Text == "." ||
                        (m_LanguageMode == LanguageMode::Beta2026 && m_Tokens[i + 1].m_Text == "::"));
            }
        }
    }
    return false;
}

auto Parser::ParseBareOwnerParams(size_t from, std::vector<std::string>& names) const -> bool
{
    names.clear();
    if (m_Position < from + 3 || m_Tokens[from].m_Text != "<" || m_Tokens[m_Position - 1].m_Text != ">")
    {
        return false;
    }
    for (size_t i = from + 1; i + 1 < m_Position; ++i)
    {
        const bool k_NameSlot = (i - from) % 2 == 1;
        if (k_NameSlot ? m_Tokens[i].m_Kind != Token::Kind::Word : m_Tokens[i].m_Text != ",")
        {
            names.clear();
            return false;
        }
        if (k_NameSlot)
        {
            names.push_back(m_Tokens[i].m_Text);
        }
    }
    if ((m_Position - from) % 2 == 0)
    {
        names.clear();
        return false;
    }
    return true;
}

auto Parser::BoundedOwnerArgs(size_t from) const -> bool
{
    int nesting = 0;
    for (size_t i = from; i < m_Position; ++i)
    {
        const auto& t = m_Tokens[i].m_Text;
        nesting += t == "<" ? 1 : t == ">" ? -1 : t == ">>" ? -2 : 0;
        if (nesting == 1 && t == ":")
        {
            return true;
        }
    }
    return false;
}

auto Parser::SkipOwnerArgs() -> std::optional<Span>
{
    if (!At("<"))
    {
        return std::nullopt;
    }
    constexpr int k_MaxDepth = 64;
    int nesting = 0;
    for (size_t i = m_Position; i < m_Tokens.size() && m_Tokens[i].m_Kind != Token::Kind::End; ++i)
    {
        const auto& t = m_Tokens[i].m_Text;
        if (t == "<")
        {
            ++nesting;
        }
        else if (t == ">")
        {
            --nesting;
        }
        else if (t == ">>")
        {
            nesting -= 2;
        }
        else if (t == ";" || t == "{" || t == "}" || t == "(" || t == "=")
        {
            return std::nullopt;
        }
        if (nesting > k_MaxDepth || nesting < 0)
        {
            return std::nullopt;
        }
        if (nesting == 0)
        {
            if (i + 1 >= m_Tokens.size() ||
                (m_Tokens[i + 1].m_Text != "." &&
                 !(m_LanguageMode == LanguageMode::Beta2026 && m_Tokens[i + 1].m_Text == "::")))
            {
                return std::nullopt;
            }
            const Span k_Span{m_Tokens[m_Position].m_Span.m_Start, m_Tokens[i].m_Span.m_End};
            m_Position = i + 1;
            return k_Span;
        }
    }
    return std::nullopt;
}

auto Parser::WrittenTokens(size_t from) const -> std::string
{
    std::string text;
    for (size_t i = from; i < m_Position; ++i)
    {
        if (i > from && (m_Tokens[i].m_Span.m_Start > m_Tokens[i - 1].m_Span.m_End || m_Tokens[i - 1].m_Text == ","))
        {
            text += ' ';
        }
        text += m_Tokens[i].m_Text;
    }
    return text;
}

void Parser::RecordOwnerArgs(Module& m, std::optional<Span> args, const std::string& keyword, const std::string& owner,
                             size_t tailStart)
{
    if (args)
    {
        std::string path; // a module path as written: `q::Holder` (paths parse dotted)
        for (const char k_C : owner)
        {
            path += k_C == '.' ? std::string("::") : std::string(1, k_C);
        }
        m.m_ExplicitOwnerArgs.push_back({path, keyword + ' ' + path + WrittenTokens(tailStart), *args, {}});
    }
}

auto Parser::ParseReceiverTail() -> Parser::ReceiverTail
{
    ReceiverTail tail;
    const auto k_Dot = Need(".");
    if (m_Stopped)
    {
        return tail;
    }
    auto first = MemberName();
    if (m_Stopped)
    {
        return tail;
    }
    std::string path = first.m_Text;
    bool moduleQualified = false;
    while (Eat("::"))
    {
        path += '.' + ParseIdentifier().m_Text;
        if (m_Stopped)
        {
            return tail;
        }
        moduleQualified = true;
    }
    if (!moduleQualified && !At(".") && !(At("<") && QualifierFollows()))
    {
        tail.m_Name = std::move(first);
        return tail;
    }
    if (m_LanguageMode == LanguageMode::Beta2026)
    {
        Fail("E0003", "interface qualifiers use '::'; write `Type::Interface<A>.member`", k_Dot.m_Span);
        return tail;
    }
    Type qualifier{path};
    if (At("<"))
    {
        qualifier.m_Args = ParseTypeArguments();
        if (m_Stopped)
        {
            return tail;
        }
    }
    tail.m_Qualifier = std::move(qualifier);
    Need(".");
    tail.m_Name = MemberName();
    return tail;
}

} // namespace Agni::SyntaxInternal
