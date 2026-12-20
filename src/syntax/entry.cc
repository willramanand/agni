#include "syntax/entry.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "language/lang_items.h"
#include "model/arena.h"
#include "model/ast.h"
#include "model/function.h"
#include "model/module.h"
#include "model/type.h"
#include "source/span.h"
#include "syntax/token.h"

namespace crux::syntax_internal {

namespace {
// R6a.4e slice 2 (D851): `fn main(): T fails E` (T = void or an integer, SO.2 D-B4) keeps
// its body as `$main`; a synthesized `fn main(): T` (i32 for void) runs it and on `err(e)` does
// `discard $io.eprintln($"error: {e}"); return 1;` (hidden `import std::io as $io`), so E
// must be a hole type (`description()` for named types, D851). Every node spans `main`.
void failing_main(Module& m, bool& text_literals) {
    auto user = std::ranges::find_if(m.functions, [](const Function& f) {
        return f.name == "main" && f.result.form == Type::Result && f.parameters.empty() &&
               f.generics.empty() && !f.receiver && !f.poisoned && f.result.element &&
               (f.result.element->name == "void" ||
                (f.result.element->form == Type::Named && f.result.element->integer()));
    });
    if (user == m.functions.end()) {
        return;
    }
    const Span span = user->span;
    const Type result = *user->result.element;
    const bool status = result.name != "void";
    const bool is_async = user->async_function;
    user->name = "$main";
    m.imports.push_back({"std.io", "$io", span, {}, false});
    const auto node = [&](Expr::Kind kind, std::string text) {
        auto e = make_expr();
        e->kind = kind;
        e->text = std::move(text);
        e->span = span;
        return e;
    };
    const auto statement = [&](Stmt::Kind kind, E expr) {
        auto st = make_stmt();
        st->kind = kind;
        st->span = span;
        st->expr = std::move(expr);
        return st;
    };
    const auto block = [&](std::vector<S> statements) {
        auto b = make_stmt();
        b->kind = Stmt::Block;
        b->span = span;
        b->statements = std::move(statements);
        return b;
    };
    const auto arm = [&](const char* variant, const char* binding, S body) {
        auto a = make_match_arm();
        a->span = span;
        a->variant = variant;
        a->positional = true;
        if (binding) {
            a->fields.push_back("payload");
            a->bindings.push_back(binding);
        }
        a->body = std::move(body);
        return a;
    };
    auto text = node(Expr::Integer, "error: ");
    text->literal = Expr::Literal::Text;
    text_literals = true;
    auto message = node(Expr::Binary, "+");
    message->interpolation = true;
    message->args.push_back(std::move(text));
    message->args.push_back(node(Expr::Name, "$e"));
    auto print = node(Expr::Call, "$io.eprintln");
    print->module_segments = 1;
    print->args.push_back(std::move(message));
    std::vector<S> failed;
    failed.push_back(statement(Stmt::Discard, std::move(print)));
    failed.push_back(statement(Stmt::Return, node(Expr::Integer, "1")));
    std::vector<S> done;
    done.push_back(
        statement(Stmt::Return, status ? node(Expr::Name, "$v") : node(Expr::Integer, "0")));
    auto match = node(Expr::Match, "");
    auto call = node(Expr::Call, "$main");
    if (is_async) {
        auto awaited = make_expr();
        awaited->kind = Expr::Await;
        awaited->span = span;
        awaited->args.push_back(std::move(call));
        call = std::move(awaited);
    }
    match->args.push_back(std::move(call));
    match->arms.push_back(arm(".ok", status ? "$v" : nullptr, block(std::move(done))));
    match->arms.push_back(arm(".err", "$e", block(std::move(failed))));
    std::vector<S> body;
    body.push_back(statement(Stmt::Match, std::move(match)));
    Function wrapper;
    wrapper.name = "main";
    wrapper.span = span;
    wrapper.async_function = is_async;
    wrapper.result = status ? result : Type{"i32"};
    wrapper.body = block(std::move(body));
    m.functions.push_back(std::move(wrapper));
}
// L10.10 (D1142): ensure `std::task` (`@runtime::hook("async_main")`) is loaded for every
// `async fn main`, and adapt non-`i32` valid exit types (`void` or non-`i32` integers) to the
// `Poll<i32>` runtime hook contract.
void async_main_wrapper(Module& m) {
    auto user = std::ranges::find_if(m.functions, [](const Function& f) {
        return f.name == "main" && f.async_function && f.parameters.empty() && f.generics.empty() &&
               !f.receiver && !f.poisoned &&
               (f.result.name == "void" || (f.result.form == Type::Named && f.result.integer()));
    });
    if (user == m.functions.end()) {
        return;
    }
    const Span span = user->span;
    const std::string task_module(lang_item_spec(LangItem::Operation).module());
    if (m.name != task_module) {
        m.imports.push_back({task_module, "$task", span, {}, false});
    }
    if (user->result.form == Type::Named && user->result.name == "i32") {
        return;
    }
    const bool returns_void = user->result.name == "void";
    user->name = "$main_op";
    auto call = make_expr();
    call->kind = Expr::Call;
    call->text = "$main_op";
    call->span = span;
    auto awaited = make_expr();
    awaited->kind = Expr::Await;
    awaited->span = span;
    awaited->args.push_back(std::move(call));
    std::vector<S> stmts;
    if (returns_void) {
        auto disc = make_stmt();
        disc->kind = Stmt::Discard;
        disc->span = span;
        disc->expr = std::move(awaited);
        stmts.push_back(std::move(disc));
        auto zero = make_expr();
        zero->kind = Expr::Integer;
        zero->text = "0";
        zero->span = span;
        auto ret = make_stmt();
        ret->kind = Stmt::Return;
        ret->span = span;
        ret->expr = std::move(zero);
        stmts.push_back(std::move(ret));
    } else {
        auto cast = make_expr();
        cast->kind = Expr::Cast;
        cast->span = span;
        cast->cast_type = Type{"i32"};
        cast->args.push_back(std::move(awaited));
        auto ret = make_stmt();
        ret->kind = Stmt::Return;
        ret->span = span;
        ret->expr = std::move(cast);
        stmts.push_back(std::move(ret));
    }
    auto blk = make_stmt();
    blk->kind = Stmt::Block;
    blk->span = span;
    blk->statements = std::move(stmts);
    Function wrapper;
    wrapper.name = "main";
    wrapper.span = span;
    wrapper.async_function = true;
    wrapper.result = Type{"i32"};
    wrapper.body = std::move(blk);
    m.functions.push_back(std::move(wrapper));
}
} // namespace

// The post-pass of every parse: the `fn main(): T fails E` wrapper (not for a `layout` parse)
// and the hidden `$text` / `$ctext` imports (D780, D785).
void FinishModule(Module& m, const std::vector<Token>& tokens, bool text_literals,
                   bool c_text_literals, bool layout) {
    // A layout parse (formatter, probe) sees the source as written: no synthesized wrapper,
    // whose nodes span `main` and would add a statement end there.
    if (!layout) {
        failing_main(m, text_literals);
        async_main_wrapper(m);
    }
    // D780: a StringView text literal (plain, `$"..."` pieces, `@build::embed_text`) or the
    // name `StringView` loads the lang item's leaf module by a hidden import (like `$Range`).
    // Annotation arguments, `c"..."` / `b"..."` and `@build::embed` bytes load nothing.
    if (m.name != "std.string.view" &&
        (text_literals || std::ranges::any_of(tokens, [](const Token& t) {
             return t.kind == Token::Word && t.text == "StringView";
         }))) {
        m.imports.push_back({"std.string.view", "$text", {}, {}, false});
    }
    // SA.5 (D785): a `c"..."` / `w"..."` literal or the name `CStr` / `WStr` loads the
    // leaf std::ffi::cstr the same way (not std::ffi: no allocator / collections).
    if (m.name != "std.ffi.cstr" &&
        (c_text_literals || std::ranges::any_of(tokens, [](const Token& t) {
             return t.kind == Token::Word && (t.text == "CStr" || t.text == "WStr");
         }))) {
        m.imports.push_back({"std.ffi.cstr", "$ctext", {}, {}, false});
    }
}

} // namespace crux::syntax_internal
