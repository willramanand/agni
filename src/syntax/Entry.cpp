#include "syntax/Entry.hpp"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "language/LangItems.hpp"
#include "model/Arena.hpp"
#include "model/Ast.hpp"
#include "model/Function.hpp"
#include "model/Module.hpp"
#include "model/Type.hpp"
#include "source/Span.hpp"
#include "syntax/Token.hpp"

namespace Agni::SyntaxInternal
{

namespace
{
// R6a.4e slice 2 (D851): `fn main(): T fails E` (T = void or an integer, SO.2
// D-B4) keeps its body as `$main`; a synthesized `fn main(): T` (i32 for void)
// runs it and on `err(e)` does `discard $io.eprintln($"error: {e}"); return 1;`
// (hidden `import std::io as $io`), so E must be a hole type (`description()`
// for named types, D851). Every node spans `main`.
void FailingMain(Module& m, bool& textLiterals)
{
    auto user = std::ranges::find_if(
        m.m_Functions,
        [](const Function& f)
        {
            return f.m_Name == "main" && f.m_Result.m_Form == Type::Form::Result && f.m_Parameters.empty() &&
                   f.m_Generics.empty() && !f.m_Receiver && !f.m_Poisoned && f.m_Result.m_Element &&
                   (f.m_Result.m_Element->m_Name == "void" ||
                    (f.m_Result.m_Element->m_Form == Type::Form::Named && f.m_Result.m_Element->Integer()));
        });
    if (user == m.m_Functions.end())
    {
        return;
    }
    const Span k_Span = user->m_Span;
    const Type k_Result = *user->m_Result.m_Element;
    const bool k_Status = k_Result.m_Name != "void";
    const bool k_IsAsync = user->m_AsyncFunction;
    user->m_Name = "$main";
    m.m_Imports.push_back({"std.io", "$io", k_Span, {}, false});
    const auto k_Node = [&](Expr::Kind kind, std::string text)
    {
        auto e = MakeExpr();
        e->m_Kind = kind;
        e->m_Text = std::move(text);
        e->m_Span = k_Span;
        return e;
    };
    const auto k_Statement = [&](Stmt::Kind kind, E expr)
    {
        auto st = MakeStmt();
        st->m_Kind = kind;
        st->m_Span = k_Span;
        st->m_Expr = std::move(expr);
        return st;
    };
    const auto k_Block = [&](std::vector<S> statements)
    {
        auto b = MakeStmt();
        b->m_Kind = Stmt::Kind::Block;
        b->m_Span = k_Span;
        b->m_Statements = std::move(statements);
        return b;
    };
    const auto k_Arm = [&](const char* variant, const char* binding, S body)
    {
        auto a = MakeMatchArm();
        a->m_Span = k_Span;
        a->m_Variant = variant;
        a->m_Positional = true;
        if (binding)
        {
            a->m_Fields.push_back("payload");
            a->m_Bindings.push_back(binding);
        }
        a->m_Body = std::move(body);
        return a;
    };
    auto text = k_Node(Expr::Kind::Integer, "error: ");
    text->m_Literal = Expr::Literal::Text;
    textLiterals = true;
    auto message = k_Node(Expr::Kind::Binary, "+");
    message->m_Interpolation = true;
    message->m_Args.push_back(std::move(text));
    message->m_Args.push_back(k_Node(Expr::Kind::Name, "$e"));
    auto print = k_Node(Expr::Kind::Call, "$io.eprintln");
    print->m_ModuleSegments = 1;
    print->m_Args.push_back(std::move(message));
    std::vector<S> failed;
    failed.push_back(k_Statement(Stmt::Kind::Discard, std::move(print)));
    failed.push_back(k_Statement(Stmt::Kind::Return, k_Node(Expr::Kind::Integer, "1")));
    std::vector<S> done;
    done.push_back(k_Statement(Stmt::Kind::Return, k_Status ? k_Node(Expr::Kind::Name, "$v") : k_Node(Expr::Kind::Integer, "0")));
    auto match = k_Node(Expr::Kind::Match, "");
    auto call = k_Node(Expr::Kind::Call, "$main");
    if (k_IsAsync)
    {
        auto awaited = MakeExpr();
        awaited->m_Kind = Expr::Kind::Await;
        awaited->m_Span = k_Span;
        awaited->m_Args.push_back(std::move(call));
        call = std::move(awaited);
    }
    match->m_Args.push_back(std::move(call));
    match->m_Arms.push_back(k_Arm(".ok", k_Status ? "$v" : nullptr, k_Block(std::move(done))));
    match->m_Arms.push_back(k_Arm(".err", "$e", k_Block(std::move(failed))));
    std::vector<S> body;
    body.push_back(k_Statement(Stmt::Kind::Match, std::move(match)));
    Function wrapper;
    wrapper.m_Name = "main";
    wrapper.m_Span = k_Span;
    wrapper.m_AsyncFunction = k_IsAsync;
    wrapper.m_Result = k_Status ? k_Result : Type{"i32"};
    wrapper.m_Body = k_Block(std::move(body));
    m.m_Functions.push_back(std::move(wrapper));
}
// L10.10 (D1142): ensure `std::task` (`@runtime::hook("async_main")`) is loaded
// for every `async fn main`, and adapt non-`i32` valid exit types (`void` or
// non-`i32` integers) to the `Poll<i32>` runtime hook contract.
void AsyncMainWrapper(Module& m)
{
    auto user = std::ranges::find_if(m.m_Functions,
                                     [](const Function& f)
                                     {
                                         return f.m_Name == "main" && f.m_AsyncFunction && f.m_Parameters.empty() &&
                                                f.m_Generics.empty() && !f.m_Receiver && !f.m_Poisoned &&
                                                (f.m_Result.m_Name == "void" ||
                                                 (f.m_Result.m_Form == Type::Form::Named && f.m_Result.Integer()));
                                     });
    if (user == m.m_Functions.end())
    {
        return;
    }
    const Span k_Span = user->m_Span;
    const std::string k_TaskModule(LangItemSpec(LangItem::Operation).Module());
    if (m.m_Name != k_TaskModule)
    {
        m.m_Imports.push_back({k_TaskModule, "$task", k_Span, {}, false});
    }
    if (user->m_Result.m_Form == Type::Form::Named && user->m_Result.m_Name == "i32")
    {
        return;
    }
    const bool k_ReturnsVoid = user->m_Result.m_Name == "void";
    user->m_Name = "$main_op";
    auto call = MakeExpr();
    call->m_Kind = Expr::Kind::Call;
    call->m_Text = "$main_op";
    call->m_Span = k_Span;
    auto awaited = MakeExpr();
    awaited->m_Kind = Expr::Kind::Await;
    awaited->m_Span = k_Span;
    awaited->m_Args.push_back(std::move(call));
    std::vector<S> stmts;
    if (k_ReturnsVoid)
    {
        auto disc = MakeStmt();
        disc->m_Kind = Stmt::Kind::Discard;
        disc->m_Span = k_Span;
        disc->m_Expr = std::move(awaited);
        stmts.push_back(std::move(disc));
        auto zero = MakeExpr();
        zero->m_Kind = Expr::Kind::Integer;
        zero->m_Text = "0";
        zero->m_Span = k_Span;
        auto ret = MakeStmt();
        ret->m_Kind = Stmt::Kind::Return;
        ret->m_Span = k_Span;
        ret->m_Expr = std::move(zero);
        stmts.push_back(std::move(ret));
    }
    else
    {
        auto cast = MakeExpr();
        cast->m_Kind = Expr::Kind::Cast;
        cast->m_Span = k_Span;
        cast->m_CastType = Type{"i32"};
        cast->m_Args.push_back(std::move(awaited));
        auto ret = MakeStmt();
        ret->m_Kind = Stmt::Kind::Return;
        ret->m_Span = k_Span;
        ret->m_Expr = std::move(cast);
        stmts.push_back(std::move(ret));
    }
    auto blk = MakeStmt();
    blk->m_Kind = Stmt::Kind::Block;
    blk->m_Span = k_Span;
    blk->m_Statements = std::move(stmts);
    Function wrapper;
    wrapper.m_Name = "main";
    wrapper.m_Span = k_Span;
    wrapper.m_AsyncFunction = true;
    wrapper.m_Result = Type{"i32"};
    wrapper.m_Body = std::move(blk);
    m.m_Functions.push_back(std::move(wrapper));
}
} // namespace

// The post-pass of every parse: the `fn main(): T fails E` wrapper (not for a
// `layout` parse) and the hidden `$text` / `$ctext` imports (D780, D785).
void FinishModule(Module& m, const std::vector<Token>& tokens, bool textLiterals, bool cTextLiterals, bool layout)
{
    // A layout parse (formatter, probe) sees the source as written: no
    // synthesized wrapper, whose nodes span `main` and would add a statement end
    // there.
    if (!layout)
    {
        FailingMain(m, textLiterals);
        AsyncMainWrapper(m);
    }
    // D780: a StringView text literal (plain, `$"..."` pieces,
    // `@build::embed_text`) or the name `StringView` loads the lang item's leaf
    // module by a hidden import (like `$Range`). Annotation arguments, `c"..."` /
    // `b"..."` and `@build::embed` bytes load nothing.
    if (m.m_Name != "std.string.view" && (textLiterals || std::ranges::any_of(tokens,
                                                                              [](const Token& t)
                                                                              {
                                                                                  return t.m_Kind == Token::Kind::Word &&
                                                                                         t.m_Text == "StringView";
                                                                              })))
    {
        m.m_Imports.push_back({"std.string.view", "$text", {}, {}, false});
    }
    // SA.5 (D785): a `c"..."` / `w"..."` literal or the name `CStr` / `WStr`
    // loads the leaf std::ffi::cstr the same way (not std::ffi: no allocator /
    // collections).
    if (m.m_Name != "std.ffi.cstr" && (cTextLiterals || std::ranges::any_of(tokens,
                                                                            [](const Token& t)
                                                                            {
                                                                                return t.m_Kind == Token::Kind::Word &&
                                                                                       (t.m_Text == "CStr" ||
                                                                                        t.m_Text == "WStr");
                                                                            })))
    {
        m.m_Imports.push_back({"std.ffi.cstr", "$ctext", {}, {}, false});
    }
}

} // namespace Agni::SyntaxInternal
