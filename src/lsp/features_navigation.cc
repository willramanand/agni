// textDocument/hover and textDocument/definition.
#include "analysis/resolution.h"
#include "analysis/resolution_index.h"
#include "bind_c/bind_c.hpp"
#include "doc/model.h"
#include "lsp/docs.h"
#include "model/display.h"
#include "model/type.h"
#include "sema/name_lookup.h"
#include "sema/receiver_view.h"
#include "lsp/server.h"
#include "support/tool_name.h"
#include "syntax/lexer.h"
#include "syntax/literals.h"
#include "syntax/path_spans.h"
#include "syntax/token.h"
#include "lsp/systems.h"

#include <array>
#include <set>

namespace crux::lsp {
// Interval indexes over this document's references and type paths, built once per analysis.
void Server::index_positions(Analysis& analysis) {
    if (analysis.reference_spans) {
        return;
    }
    std::vector<IntervalIndex::Entry> references;
    for (size_t i = 0; i < analysis.index.references.size(); ++i) {
        const auto& reference = analysis.index.references[i];
        if (reference.file == analysis.source->path) {
            references.push_back({reference.span.start, reference.span.end, i});
        }
    }
    std::vector<IntervalIndex::Entry> type_paths;
    type_paths.reserve(analysis.layout.type_paths.size());
    for (size_t i = 0; i < analysis.layout.type_paths.size(); ++i) {
        type_paths.push_back(
            {analysis.layout.type_paths[i].start, analysis.layout.type_paths[i].end, i});
    }
    analysis.reference_spans.emplace(std::move(references));
    analysis.type_path_spans.emplace(std::move(type_paths));
    ++stats.position_indexes;
}
namespace {
// c-raw-mem-ed4: a `Self` / `drop fn` target word and the struct / enum it names.
struct OwnerWord {
    Span span;
    std::string owner;
    bool self = false;
};
std::optional<OwnerWord> owner_word(const Analysis& analysis, size_t offset);
std::string owner_word_note(const OwnerWord& word, const std::string& params);
std::optional<std::pair<Span, std::string>> user_annotation_site(const Analysis& analysis,
                                                                 size_t offset, bool full_span) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto scan = [&](const std::vector<UserAnnotation>& list)
        -> std::optional<std::pair<Span, std::string>> {
        for (const auto& ua : list) {
            const Span span = full_span ? ua.span : ua.path_span;
            if (!ua.display_value.empty() && span.start <= offset && offset < span.end) {
                return std::pair{span, ua.display_value};
            }
        }
        return std::nullopt;
    };
    const auto& mod = analysis.program->units[0]->module;
    for (const auto& s : mod.structures) {
        if (auto v = scan(s.user_annotations)) {
            return v;
        }
        for (const auto& f : s.fields) {
            if (auto v = scan(f.user_annotations)) {
                return v;
            }
        }
    }
    for (const auto& e : mod.enumerations) {
        if (auto v = scan(e.user_annotations)) {
            return v;
        }
        for (const auto& var : e.variants) {
            if (auto v = scan(var.user_annotations)) {
                return v;
            }
            for (const auto& f : var.fields) {
                if (auto v = scan(f.user_annotations)) {
                    return v;
                }
            }
        }
    }
    for (const auto& fn : mod.functions) {
        if (auto v = scan(fn.user_annotations)) {
            return v;
        }
    }
    return std::nullopt;
}
std::optional<std::string> user_annotation_value(const Analysis& analysis, size_t offset) {
    if (auto hit = user_annotation_site(analysis, offset, false)) {
        return std::move(hit->second);
    }
    return std::nullopt;
}
} // namespace
// The checker-recorded link under `offset` (the innermost; ties -> the first recorded), else a
// type path resolved by the checker.
std::optional<SymbolReference> Server::resolve_at(Analysis& analysis, size_t offset) {
    index_positions(analysis);
    const SymbolReference* best = nullptr;
    for (const auto i : analysis.reference_spans->containing(offset)) {
        const auto& reference = analysis.index.references[i];
        if (!best ||
            reference.span.end - reference.span.start < best->span.end - best->span.start) {
            best = &reference;
        }
    }
    if (best) {
        return *best;
    }
    if (!analysis.program || analysis.program->units.empty()) {
        return {};
    }
    const auto& text = analysis.source->text;
    for (const auto path : analysis.type_path_spans->containing(offset)) {
        const auto& type_path = analysis.layout.type_paths[path];
        const auto segments = PathSpans(text, type_path.start, type_path.end);
        std::string name;
        for (size_t i = 0; i < segments.size(); ++i) {
            name += (i ? "." : "") +
                    text.substr(segments[i].start, segments[i].end - segments[i].start);
            if (offset < segments[i].start || offset > segments[i].end) {
                continue;
            }
            std::optional<SymbolReference> found;
            const auto& unit = *analysis.program->units[0];
            if (i + 1 == segments.size()) {
                found = resolve_type_reference(*analysis.program, 0, name);
            } else if (auto module = unit.imports.find(name); module != unit.imports.end()) {
                found = describe_module(*analysis.program->units.at(module->second));
            }
            if (found) {
                found->file = analysis.source->path;
                found->span = segments[i];
            } else if (name == "Self") {
                break; // the method's owner, below
            }
            return found;
        }
    }
    const auto word = owner_word(analysis, offset);
    if (!word) {
        return {};
    }
    auto found = resolve_type_reference(*analysis.program, 0, word->owner);
    if (found) {
        found->file = analysis.source->path;
        found->span = word->span;
    }
    return found;
}
namespace {
// c-raw-mem-ed4: `Self` inside a method (D482) and the target of `drop fn Holder(..)` (D480)
// name the owning struct / enum; the checker records no link for either spelling.
std::optional<OwnerWord> owner_word(const Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    const auto at = std::partition_point(
        tokens.begin(), tokens.end(), [&](const Token& token) { return token.span.end < offset; });
    if (at == tokens.end() || at->span.start > offset || at->kind != Token::kWord) {
        return std::nullopt;
    }
    OwnerWord word{at->span, "", at->text == "Self"};
    if (word.self) {
        for (const auto& function : analysis.program->units[0]->module.functions) {
            if (function.span.start <= offset && offset < function.span.end) {
                const auto dot = function.name.find('.');
                word.owner = !function.destructor_target.empty() ? function.destructor_target
                             : dot != std::string::npos          ? function.name.substr(0, dot)
                                                                 : std::string();
                break;
            }
        }
    } else if (at - tokens.begin() >= 2 && at[-1].text == "fn" && at[-2].text == "drop") {
        word.owner = at->text;
    }
    if (word.owner.empty()) {
        return std::nullopt;
    }
    return word;
}
// The note for an OwnerWord hover: what `Self` stands for / that the destructor runs per
// instance of a generic struct. `params` = the owner's written `<A, B>` (empty: not generic).
std::string owner_word_note(const OwnerWord& word, const std::string& params) {
    const auto shown = "`" + word.owner + params + "`";
    if (word.self) {
        return "`Self` here is " + shown +
               (params.empty() ? "." : " (the parametric instance of this method).");
    }
    return params.empty()
               ? "Destructor of " + shown + "."
               : "Destructor of generic " + shown + ": runs per instance (each concrete `" +
                     word.owner + "<..>` drops through its own copy).";
}
} // namespace
// D262: `new T`: the cursor on the `new` keyword answers with what the allocation owns.
std::optional<std::pair<Span, std::string>> Server::new_site(Analysis& analysis, size_t offset) {
    // Parser tokens, not a text scan: `new` inside a comment or string is no allocation.
    const auto& tokens = analysis.layout.tokens;
    // The token holding the offset; a token ending exactly there (`take(` before `new`) is only
    // the neighbour, so it counts when no token starts at or after the offset.
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& token) { return token.span.end <= offset; });
    if ((at == tokens.end() || at->span.start > offset) && at != tokens.begin()) {
        --at;
    }
    if (at == tokens.end() || at->kind != Token::kWord || at->text != "new" ||
        at->span.start > offset || at->span.end < offset) {
        return std::nullopt;
    }
    const auto start = at->span.start, end = at->span.end;
    // The checker records no link for the type of a `new`: resolve the spelled path from the root.
    std::string name, spelled; // spelled: as written (`mod::T`, c-debt-batch10)
    // Words joined by `::`: step over each `::` to the next word.
    for (++at; at != tokens.end() && at->kind == Token::kWord; at += 2) {
        name += at->text;
        spelled += at->text;
        if (at + 1 == tokens.end() || at[1].text != "::") {
            break;
        }
        name += '.';
        spelled += "::";
    }
    if (name.empty() || !analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto found = resolve_type_reference(*analysis.program, 0, name);
    if (!found) {
        return std::nullopt;
    }
    auto note = new_allocation(analysis, *found, spelled);
    if (note.empty()) {
        return std::nullopt;
    }
    return std::make_pair(Span{start, end}, std::move(note));
}
// R2 literals (no symbol, so no checker link): a char / byte literal answers with its type and
// scalar (`U+0041`), a text literal with `StringView` and its decoded byte length. The token is
// decoded by the lexer's own helpers on a scratch Source, so escapes read exactly as compiled; a
// malformed literal (E0008 / E0007) has no hover beyond its diagnostic.
namespace {
// The checker folds a constant `$"..."` in place to one text literal (D607) keeping the literal's
// span; nullptr when it did not (runtime hole: E0901) or the literal sits inside an outer
// interpolation that folded first (its operands are gone). Iterative: bodies nest deeply.
const Expr* folded_text(const Module& module, Span span) {
    std::vector<const Expr*> exprs;
    std::vector<const Stmt*> stmts;
    for (const auto& function : module.functions) {
        if (function.body) {
            stmts.push_back(function.body.get());
        }
    }
    for (const auto& constant : module.constants) {
        if (constant.expr) {
            exprs.push_back(constant.expr.get());
        }
    }
    for (const auto& global : module.globals) {
        if (global.initializer) {
            exprs.push_back(global.initializer.get());
        }
    }
    while (!exprs.empty() || !stmts.empty()) {
        if (!stmts.empty()) {
            const auto* stmt = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&stmt->expr, &stmt->condition, &stmt->place}) {
                if (*e) {
                    exprs.push_back(e->get());
                }
            }
            for (const auto& child : stmt->statements) {
                if (child) {
                    stmts.push_back(child.get());
                }
            }
            for (const auto* s : {&stmt->body, &stmt->otherwise, &stmt->init, &stmt->increment}) {
                if (*s) {
                    stmts.push_back(s->get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        // The text segments and joins of one literal all carry its span: the outermost node
        // (seen first) decides; an unfolded join means a runtime hole.
        if (e->span.start == span.start && e->span.end == span.end) {
            if (e->kind == Expr::Integer && e->literal == Expr::Literal::Text) {
                return e;
            }
            if (e->kind == Expr::Binary && e->interpolation) {
                return nullptr;
            }
        }
        for (const auto& arg : e->args) {
            if (arg) {
                exprs.push_back(arg.get());
            }
        }
        for (const auto& arm : e->arms) {
            if (arm && arm->guard) {
                exprs.push_back(arm->guard.get());
            }
            if (arm && arm->expr) {
                exprs.push_back(arm->expr.get());
            }
            if (arm && arm->body) {
                stmts.push_back(arm->body.get());
            }
        }
    }
    return nullptr;
}
// Every checked expression of `module` (bodies, constants, globals, module static_asserts),
// outer before inner. Iterative: bodies nest deeply.
void each_expr(const Module& module, const std::function<void(const Expr&)>& visit) {
    std::vector<const Expr*> exprs;
    std::vector<const Stmt*> stmts;
    for (const auto& function : module.functions) {
        if (function.body) {
            stmts.push_back(function.body.get());
        }
    }
    for (const auto& constant : module.constants) {
        if (constant.expr) {
            exprs.push_back(constant.expr.get());
        }
    }
    for (const auto& global : module.globals) {
        if (global.initializer) {
            exprs.push_back(global.initializer.get());
        }
    }
    for (const auto& assertion : module.static_asserts) {
        if (assertion.expr) {
            exprs.push_back(assertion.expr.get());
        }
    }
    while (!exprs.empty() || !stmts.empty()) {
        if (!stmts.empty()) {
            const auto* stmt = stmts.back();
            stmts.pop_back();
            for (const auto* e : {&stmt->expr, &stmt->condition, &stmt->place}) {
                if (*e) {
                    exprs.push_back(e->get());
                }
            }
            for (const auto& child : stmt->statements) {
                if (child) {
                    stmts.push_back(child.get());
                }
            }
            for (const auto* s : {&stmt->body, &stmt->otherwise, &stmt->init, &stmt->increment}) {
                if (*s) {
                    stmts.push_back(s->get());
                }
            }
            continue;
        }
        const auto* e = exprs.back();
        exprs.pop_back();
        visit(*e);
        for (const auto& arg : e->args) {
            if (arg) {
                exprs.push_back(arg.get());
            }
        }
        for (const auto& arm : e->arms) {
            if (arm && arm->guard) {
                exprs.push_back(arm->guard.get());
            }
            if (arm && arm->expr) {
                exprs.push_back(arm->expr.get());
            }
            if (arm && arm->body) {
                stmts.push_back(arm->body.get());
            }
        }
    }
}
// A folded value as one short quoted line: escapes for quotes / backslashes / controls, cut
// on a UTF-8 boundary past 77 bytes.
const Unit* unit_by_path(const Program& program, const std::string& path) {
    for (const auto& u : program.units) {
        if (u->source && u->source->path == path) {
            return u.get();
        }
    }
    return nullptr;
}
struct LocalBindingInfo {
    const Function* fn = nullptr;
    const Type* type = nullptr;
    int symbol = -1;
    const Expr* initializer = nullptr;
    std::string name;
};
std::optional<LocalBindingInfo> find_local_binding(const Module& module, const std::string& text,
                                                   Span decl) {
    if (decl.end <= decl.start || decl.end > text.size()) {
        return std::nullopt;
    }
    const std::string name = text.substr(decl.start, decl.end - decl.start);
    const Function* enclosing = nullptr;
    for (const auto& f : module.functions) {
        if (f.span.start <= decl.start && decl.end <= f.span.end) {
            if (!enclosing ||
                (f.span.end - f.span.start) < (enclosing->span.end - enclosing->span.start)) {
                enclosing = &f;
            }
        }
    }
    if (!enclosing) {
        return std::nullopt;
    }
    const auto same_span = [](Span a, Span b) { return a.start == b.start && a.end == b.end; };
    for (const auto& p : enclosing->parameters) {
        if (p.name == name && same_span(IdentifierSpan(text, p.span, p.name), decl)) {
            return LocalBindingInfo{enclosing, &p.type, p.symbol, nullptr, p.name};
        }
    }
    struct Finder {
        const Function* enclosing;
        const std::string& text;
        const std::string& name;
        Span decl;
        std::optional<LocalBindingInfo> found;
        void visit_expr(const Expr& e) {
            if (found) {
                return;
            }
            for (const auto& a : e.args) {
                if (a) {
                    visit_expr(*a);
                }
            }
            for (const auto& arm : e.arms) {
                if (!arm || found) {
                    continue;
                }
                if (arm->span.start <= decl.start && decl.end <= arm->span.end) {
                    if (arm->guard) {
                        visit_expr(*arm->guard);
                    }
                    if (arm->expr) {
                        visit_expr(*arm->expr);
                    }
                    if (arm->body) {
                        visit_stmt(*arm->body);
                    }
                    if (found) {
                        return;
                    }
                    const size_t n =
                        std::min({arm->bindings.size(), arm->symbols.size(), arm->types.size()});
                    for (size_t i = 0; i < n; ++i) {
                        if (arm->symbols[i] >= 0 && arm->bindings[i] == name &&
                            IdentifierSpan(text, arm->span, arm->bindings[i]).start ==
                                decl.start &&
                            IdentifierSpan(text, arm->span, arm->bindings[i]).end == decl.end) {
                            found = LocalBindingInfo{enclosing, &arm->types[i], arm->symbols[i],
                                                     nullptr, arm->bindings[i]};
                            return;
                        }
                    }
                }
            }
        }
        void visit_stmt(const Stmt& st) {
            if (found) {
                return;
            }
            if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet || st.kind == Stmt::For) &&
                st.symbol >= 0 && st.name == name && st.span.start <= decl.start &&
                decl.end <= st.span.end) {
                const Span id = IdentifierSpan(text, st.span, st.name);
                if (id.start == decl.start && id.end == decl.end) {
                    found = LocalBindingInfo{enclosing, &st.type, st.symbol,
                                             st.kind == Stmt::Binding ? st.expr.get() : nullptr,
                                             st.name};
                    return;
                }
            }
            for (const Expr* e : {st.expr.get(), st.condition.get(), st.place.get()}) {
                if (e) {
                    visit_expr(*e);
                }
            }
            for (const auto& s_inner : st.statements) {
                if (s_inner) {
                    visit_stmt(*s_inner);
                }
            }
            for (const auto* branch :
                 {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
                if (branch) {
                    visit_stmt(*branch);
                }
            }
        }
    };
    Finder finder{enclosing, text, name, decl, std::nullopt};
    if (enclosing->body) {
        finder.visit_stmt(*enclosing->body);
    }
    return finder.found;
}
const Function* closure_from_expr(const Program& program, const Module& module, const Expr* e,
                                  int depth = 0) {
    if (!e || depth > 16) {
        return nullptr;
    }
    if (e->type.form == Type::Named && program.structures) {
        if (auto it = program.structures->find(e->type.name);
            it != program.structures->end() && it->second->closure) {
            return it->second->closure;
        }
    }
    if (e->kind == Expr::Name && e->text.starts_with("$closure")) {
        for (const auto& f : module.functions) {
            if (f.name == e->text && f.closure) {
                return &f;
            }
        }
    }
    for (const auto& a : e->args) {
        if (const auto* hit = closure_from_expr(program, module, a.get(), depth + 1)) {
            return hit;
        }
    }
    return nullptr;
}
enum class CapQuery { Copy, Transfer, Share };
std::string cap_failing_path(const Program& program, const Type& t, CapQuery query,
                             std::set<std::string>& seen, int depth = 0) {
    if (depth > 24) {
        return {};
    }
    const Caps c = t.caps();
    if ((query == CapQuery::Copy && c.copyable) || (query == CapQuery::Transfer && c.transfer) ||
        (query == CapQuery::Share && c.share)) {
        return {};
    }
    const std::string shown = "`" + display_type(t) + "`";
    switch (t.form) {
    case Type::Owner:
        if (query == CapQuery::Copy) {
            return shown + " is an owner (`own`)";
        }
        return t.element ? cap_failing_path(program, *t.element, query, seen, depth + 1) : shown;
    case Type::MutableReference:
        if (query == CapQuery::Copy) {
            return shown + " is an exclusive reference";
        }
        return t.element ? cap_failing_path(program, *t.element, query, seen, depth + 1) : shown;
    case Type::SharedReference:
        return t.element ? cap_failing_path(program, *t.element, CapQuery::Share, seen, depth + 1)
                         : shown;
    case Type::Pointer:
    case Type::ConstPointer:
        return shown + " is a raw pointer";
    case Type::Interface:
        return shown + " is a dynamically dispatched interface";
    case Type::Parameter:
        return shown + " lacks `" +
               std::string(query == CapQuery::Copy       ? "Copy"
                           : query == CapQuery::Transfer ? "Transfer"
                                                         : "Share") +
               "` bound";
    case Type::Array:
    case Type::Optional:
        return t.element ? cap_failing_path(program, *t.element, query, seen, depth + 1) : shown;
    case Type::Result: {
        if (t.element) {
            if (auto w = cap_failing_path(program, *t.element, query, seen, depth + 1);
                !w.empty()) {
                return w;
            }
        }
        return t.error ? cap_failing_path(program, *t.error, query, seen, depth + 1)
                       : std::string();
    }
    case Type::Named: {
        if (!seen.insert(t.name.str()).second) {
            return {};
        }
        if (query == CapQuery::Copy && t.traits && t.traits->linear) {
            return shown + " is linear";
        }
        if (program.structures) {
            if (auto it = program.structures->find(t.name); it != program.structures->end()) {
                const Structure& st = *it->second;
                const Structure* root = st.instance_of ? st.instance_of : &st;
                if (query == CapQuery::Copy) {
                    if (root->not_copy) {
                        return shown + " opted out of `Copy` (`!Copy`)";
                    }
                    if (program.strict_capability_promises && root->public_symbol && !root->tuple &&
                        !root->promised_copy && !root->promised_plain) {
                        return shown + " is a public type without `impl Copy`";
                    }
                    if (st.has_destructor()) {
                        return shown + " defines `drop fn`";
                    }
                } else if ((query == CapQuery::Transfer && root->not_transfer) ||
                           (query == CapQuery::Share && root->not_share)) {
                    return shown + " opted out of `" +
                           std::string(query == CapQuery::Transfer ? "Transfer" : "Share") + "`";
                }
                for (const auto& f : st.fields) {
                    if (auto w = cap_failing_path(program, f.type, query, seen, depth + 1);
                        !w.empty()) {
                        return "field `" + f.name + ": " + display_type(f.type) + "` (" + w + ")";
                    }
                }
            }
        }
        if (program.enumerations) {
            if (auto it = program.enumerations->find(t.name); it != program.enumerations->end()) {
                const Enumeration& en = *it->second;
                const Enumeration* root = en.instance_of ? en.instance_of : &en;
                if (query == CapQuery::Copy) {
                    if (root->not_copy) {
                        return shown + " opted out of `Copy` (`!Copy`)";
                    }
                    if (program.strict_capability_promises && root->public_symbol &&
                        !root->promised_copy && !root->promised_plain) {
                        return shown + " is a public type without `impl Copy`";
                    }
                    if (en.has_destructor()) {
                        return shown + " defines `drop fn`";
                    }
                } else if ((query == CapQuery::Transfer && root->not_transfer) ||
                           (query == CapQuery::Share && root->not_share)) {
                    return shown + " opted out of `" +
                           std::string(query == CapQuery::Transfer ? "Transfer" : "Share") + "`";
                }
                for (const auto& v : en.variants) {
                    for (const auto& f : v.fields) {
                        if (auto w = cap_failing_path(program, f.type, query, seen, depth + 1);
                            !w.empty()) {
                            return "variant `" + v.name + "." + f.name + ": " +
                                   display_type(f.type) + "` (" + w + ")";
                        }
                    }
                }
            }
        }
        return shown + " lacks capability";
    }
    default:
        return {};
    }
}
bool interesting_ownership_caps(const Type& type) {
    const Caps c = type.caps();
    return !c.copyable || !c.transfer || !c.share || c.borrows || c.linear || c.cleanup;
}
void append_capability_lines(std::vector<std::string>& lines, const Program& program,
                             const Type& type, bool force = false) {
    if (!force && !interesting_ownership_caps(type)) {
        return;
    }
    const Caps c = type.caps();
    std::string summary = std::string("Caps: `Copy=") + (c.copyable ? "yes" : "no") +
                          "`, `Transfer=" + (c.transfer ? "yes" : "no") +
                          "`, `Share=" + (c.share ? "yes" : "no") +
                          "`, `Plain=" + (c.plain ? "yes" : "no") + "`";
    if (c.linear) {
        summary += ", `Linear`";
    }
    if (c.cleanup) {
        summary += ", `Drop`";
    }
    if (c.borrows) {
        summary += ", `Borrows`";
    }
    lines.push_back(std::move(summary));
    const auto add_fail = [&](const char* label, CapQuery q) {
        std::set<std::string> seen;
        const std::string why = cap_failing_path(program, type, q, seen);
        if (!why.empty()) {
            lines.push_back(std::string("!") + label + ": " + why);
        }
    };
    if (!c.copyable) {
        add_fail("Copy", CapQuery::Copy);
    }
    if (!c.transfer) {
        add_fail("Transfer", CapQuery::Transfer);
    }
    if (!c.share) {
        add_fail("Share", CapQuery::Share);
    }
}
std::string format_captures_line(const Function& closure_fn) {
    if (!closure_fn.closure || closure_fn.closure_captures.empty()) {
        return {};
    }
    std::string out = "Closure captures: ";
    for (size_t i = 0; i < closure_fn.closure_captures.size(); ++i) {
        const auto& cap = closure_fn.closure_captures[i];
        const char* mode =
            cap.moved ? (cap.consumed ? "move, once" : "move")
            : (cap.reborrow == 2 || cap.assigned || cap.receiver || cap.written_through) ? "&mut"
                                                                                         : "&";
        if (i > 0) {
            out += ", ";
        }
        out += "`" + cap.name + "` (" + mode + ")";
    }
    return out;
}
struct AsyncAwaitSummary {
    size_t await_points = 0;
    std::vector<std::tuple<std::string, int, const Type*>> live_bindings;
};
AsyncAwaitSummary collect_async_live_vars(const Function& fn) {
    AsyncAwaitSummary summary;
    if (!fn.async_function || !fn.body) {
        return summary;
    }
    struct BindingSpan {
        std::string name;
        int symbol = -1;
        const Type* type = nullptr;
        size_t first_def = 0;
        size_t last_use = 0;
    };
    std::vector<BindingSpan> bindings;
    std::vector<size_t> await_positions;
    bindings.reserve(fn.parameters.size());
    for (const auto& p : fn.parameters) {
        bindings.push_back({p.name, p.symbol, &p.type, p.span.start, p.span.end});
    }
    struct AsyncCollector {
        std::vector<BindingSpan>& bindings;
        std::vector<size_t>& await_positions;
        void record_use(const std::string& name, int sym, size_t end_pos) {
            for (auto it = bindings.rbegin(); it != bindings.rend(); ++it) {
                if ((sym >= 0 && it->symbol == sym) || (sym < 0 && it->name == name)) {
                    it->last_use = std::max(it->last_use, end_pos);
                    return;
                }
            }
        }
        void visit_expr(const Expr& e) {
            if (e.kind == Expr::Await) {
                await_positions.push_back(e.span.start);
            }
            if (e.kind == Expr::Name && !e.text.empty()) {
                record_use(e.text, e.symbol, e.span.end);
            }
            for (const auto& a : e.args) {
                if (a) {
                    visit_expr(*a);
                }
            }
            for (const auto& arm : e.arms) {
                if (!arm) {
                    continue;
                }
                const size_t n =
                    std::min({arm->bindings.size(), arm->symbols.size(), arm->types.size()});
                for (size_t i = 0; i < n; ++i) {
                    if (arm->symbols[i] >= 0 && !arm->bindings[i].empty() &&
                        arm->bindings[i] != "_" && !arm->bindings[i].starts_with('$')) {
                        bindings.push_back({arm->bindings[i], arm->symbols[i], &arm->types[i],
                                            arm->span.start, arm->span.start});
                    }
                }
                if (arm->guard) {
                    visit_expr(*arm->guard);
                }
                if (arm->body) {
                    visit_stmt(*arm->body);
                }
                if (arm->expr) {
                    visit_expr(*arm->expr);
                }
            }
        }
        void visit_stmt(const Stmt& st) {
            if ((st.kind == Stmt::Binding || st.kind == Stmt::IfLet || st.kind == Stmt::For) &&
                !st.name.empty() && !st.name.starts_with('$')) {
                const size_t init_use = st.kind == Stmt::Binding ? st.span.end : st.span.start;
                bindings.push_back({st.name, st.symbol, &st.type, st.span.start, init_use});
            }
            for (const Expr* e : {st.expr.get(), st.condition.get(), st.place.get()}) {
                if (e) {
                    visit_expr(*e);
                }
            }
            for (const auto& inner : st.statements) {
                if (inner) {
                    visit_stmt(*inner);
                }
            }
            for (const Stmt* branch :
                 {st.body.get(), st.otherwise.get(), st.init.get(), st.increment.get()}) {
                if (branch) {
                    visit_stmt(*branch);
                }
            }
        }
    };
    AsyncCollector collector{bindings, await_positions};
    collector.visit_stmt(*fn.body);
    summary.await_points = await_positions.size();
    for (const auto& b : bindings) {
        const bool crosses = std::ranges::any_of(
            await_positions, [&](size_t aw) { return b.first_def < aw && aw < b.last_use; });
        if (crosses) {
            summary.live_bindings.emplace_back(b.name, b.symbol, b.type);
        }
    }
    return summary;
}
std::string format_async_frame_line(const Function& fn) {
    if (!fn.async_function) {
        return {};
    }
    size_t states = fn.async_op ? fn.async_op->async_states : 0;
    std::vector<std::string> held;
    if (fn.async_op && !fn.async_op->async_slots.empty() && states > 0) {
        const Structure& op = *fn.async_op;
        for (const auto& slot : op.async_slots) {
            if (slot.value >= op.fields.size()) {
                continue;
            }
            const auto& field = op.fields[slot.value];
            const auto dollar = field.name.find('$');
            const std::string_view bare = dollar == std::string::npos
                                              ? std::string_view(field.name)
                                              : std::string_view(field.name).substr(0, dollar);
            if (bare.empty() || bare.starts_with('$')) {
                continue;
            }
            held.push_back("`" + std::string(bare) + ": " + display_type(field.type) + "`");
        }
    } else {
        const auto summary = collect_async_live_vars(fn);
        states = summary.await_points;
        for (const auto& [bname, _sym, btype] : summary.live_bindings) {
            held.push_back("`" + bname + (btype ? ": " + display_type(*btype) : std::string()) +
                           "`");
        }
    }
    std::string out = "Live across await (" + std::to_string(states) +
                      (states == 1 ? " await point): " : " await points): ");
    if (held.empty()) {
        out += "none";
    } else {
        for (size_t i = 0; i < held.size(); ++i) {
            if (i > 0) {
                out += ", ";
            }
            out += held[i];
        }
    }
    return out;
}
std::string ownership_hover_notes(const Analysis& analysis, const SymbolReference& found,
                                  const std::string& systems) {
    if (!analysis.program || found.target.empty()) {
        return {};
    }
    const Program& program = *analysis.program;
    const Unit* unit = unit_by_path(program, found.target);
    if (!unit) {
        return {};
    }
    std::vector<std::string> lines;
    const auto matches_span = [&](Span outer) {
        return outer.start <= found.declaration.start && found.declaration.end <= outer.end;
    };
    switch (found.kind) {
    case SymbolReference::Function:
    case SymbolReference::Method: {
        for (const auto& fn : unit->module.functions) {
            if (describe(*unit, fn).declaration.start != found.declaration.start ||
                describe(*unit, fn).declaration.end != found.declaration.end) {
                continue;
            }
            if (!fn.inferred_receiver_view.active && fn.exported_receiver_view.active &&
                systems.find("receiver view:") == std::string::npos) {
                const std::string formatted =
                    format_receiver_view(program, fn, fn.exported_receiver_view);
                if (!formatted.empty()) {
                    lines.push_back("Receiver view: `" + formatted + "`");
                }
            }
            if (fn.result.contains_borrow()) {
                std::vector<std::string> origins;
                const auto append_fields = [&](std::string base) {
                    for (const auto& field_name : fn.borrow_from_fields) {
                        base += "." + field_name;
                    }
                    return base;
                };
                if (!fn.borrow_from.empty()) {
                    origins.push_back(append_fields(fn.borrow_from));
                } else if (fn.borrow_source && *fn.borrow_source < fn.parameters.size()) {
                    origins.push_back(append_fields(fn.parameters[*fn.borrow_source].name));
                }
                for (const auto& more : fn.borrow_from_more) {
                    origins.push_back(more);
                }
                if (origins.empty()) {
                    lines.push_back("Borrow origin: static read-only");
                } else {
                    std::string origin_line = "Borrow origin: `from ";
                    for (size_t i = 0; i < origins.size(); ++i) {
                        if (i > 0) {
                            origin_line += ", ";
                        }
                        origin_line += origins[i];
                    }
                    origin_line += '`';
                    lines.push_back(std::move(origin_line));
                }
            }
            if (const std::string cap_line = format_captures_line(fn); !cap_line.empty()) {
                lines.push_back(cap_line);
            }
            if (const std::string async_line = format_async_frame_line(fn); !async_line.empty()) {
                lines.push_back(async_line);
            }
            if (fn.result.form == Type::Owner && fn.result.element) {
                lines.push_back("Allocation: returns heap-allocated `own " +
                                display_type(*fn.result.element) + "`");
            } else if (!fn.public_symbol) {
                const auto card = doc::DeriveContract(program, *unit, fn);
                if (card.alloc != doc::ContractLevel::kNo) {
                    lines.push_back(std::string("Allocation: alloc=") +
                                    doc::ContractLevelName(card.alloc));
                }
            }
            break;
        }
        break;
    }
    case SymbolReference::Structure:
        for (const auto& st : unit->module.structures) {
            if (!matches_span(st.span)) {
                continue;
            }
            if (!st.poisoned && !st.placeholder) {
                if (st.closure) {
                    if (const std::string cap_line = format_captures_line(*st.closure);
                        !cap_line.empty()) {
                        lines.push_back(cap_line);
                    }
                }
                append_capability_lines(lines, program, st.type, true);
            }
            break;
        }
        break;
    case SymbolReference::Enumeration:
        for (const auto& en : unit->module.enumerations) {
            if (!matches_span(en.span)) {
                continue;
            }
            if (!en.poisoned && !en.placeholder) {
                append_capability_lines(lines, program, en.type, true);
            }
            break;
        }
        break;
    case SymbolReference::Field:
        for (const auto& st : unit->module.structures) {
            if (!matches_span(st.span)) {
                continue;
            }
            for (const auto& field : st.fields) {
                if (field.span.start <= found.declaration.start &&
                    found.declaration.end <= field.span.end) {
                    append_capability_lines(lines, program, field.type);
                    if (field.type.form == Type::Owner && field.type.element) {
                        lines.push_back("Allocation: owns heap `own " +
                                        display_type(*field.type.element) + "`");
                    }
                    break;
                }
            }
            break;
        }
        break;
    case SymbolReference::Constant:
        for (const auto& constant : unit->module.constants) {
            if (matches_span(constant.span) && !constant.poisoned && constant.expr) {
                append_capability_lines(lines, program, constant.expr->type);
                break;
            }
        }
        break;
    case SymbolReference::Local: {
        if (const auto info =
                find_local_binding(unit->module, unit->source->text, found.declaration);
            info && info->type) {
            const Type& local_type = *info->type;
            if (local_type.form == Type::Owner && local_type.element) {
                lines.push_back("Allocation: owns heap `own " + display_type(*local_type.element) +
                                "`");
            }
            const Function* closure_fn =
                closure_from_expr(program, unit->module, info->initializer);
            if (!closure_fn && local_type.form == Type::Named && program.structures) {
                if (auto st = program.structures->find(local_type.name);
                    st != program.structures->end()) {
                    closure_fn = st->second->closure;
                }
            }
            if (closure_fn) {
                if (const std::string cap_line = format_captures_line(*closure_fn);
                    !cap_line.empty()) {
                    lines.push_back(cap_line);
                } else {
                    lines.push_back("Closure captures: none");
                }
            }
            if (info->fn && info->fn->async_function) {
                size_t states = info->fn->async_op ? info->fn->async_op->async_states : 0;
                bool live = false;
                if (states > 0 && info->fn->async_op && !info->fn->async_op->async_slots.empty() &&
                    info->symbol >= 0) {
                    live = std::ranges::any_of(info->fn->async_op->async_slots,
                                               [&](const Structure::AsyncSlot& slot) {
                                                   return slot.symbol == info->symbol;
                                               });
                } else {
                    const auto summary = collect_async_live_vars(*info->fn);
                    states = summary.await_points;
                    live = std::ranges::any_of(summary.live_bindings, [&](const auto& entry) {
                        const auto& [bname, bsym, _bt] = entry;
                        return (info->symbol >= 0 && bsym == info->symbol) ||
                               (info->symbol < 0 && !info->name.empty() && bname == info->name);
                    });
                }
                if (states > 0) {
                    lines.push_back(std::string("Across await: ") +
                                    (live ? "live in async frame (" + std::to_string(states) +
                                                (states == 1 ? " await point)" : " await points)")
                                          : "not stored across await"));
                }
            }
            append_capability_lines(lines, program, local_type);
        }
        break;
    }
    default:
        break;
    }
    std::string out;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) {
            out += '\n';
        }
        out += lines[i];
    }
    return out;
}
std::string quoted_value(const std::string& value) {
    std::string out = "\"";
    size_t i = 0;
    for (; i < value.size() && out.size() < 78; ++i) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c == '"' || c == '\\') {
            out += '\\';
            out += static_cast<char>(c);
        } else if (c == '\n') {
            out += "\\n";
        } else if (c == '\r') {
            out += "\\r";
        } else if (c == '\t') {
            out += "\\t";
        } else if (c < 0x20 || c == 0x7f) {
            char hex[16];
            std::snprintf(hex, sizeof hex, "\\u{%X}", static_cast<unsigned>(c));
            out += hex;
        } else {
            out += static_cast<char>(c);
        }
    }
    while (i < value.size() && (static_cast<unsigned char>(value[i]) & 0xc0) == 0x80) {
        out += value[i++]; // finish the scalar the cut stopped inside
    }
    return out + (i < value.size() ? "...\"" : "\"");
}
} // namespace
std::optional<std::pair<Span, std::string>> Server::literal_site(Analysis& analysis,
                                                                 size_t offset) {
    const auto& tokens = analysis.layout.tokens;
    auto found = std::partition_point(tokens.begin(), tokens.end(),
                                      [&](const Token& token) { return token.span.end <= offset; });
    if (found == tokens.end() || found->span.start > offset ||
        (found->kind != Token::kChar && found->kind != Token::kText)) {
        return std::nullopt;
    }
    // Inside a `$"` hole (c-lsp-interp): the literal under the cursor in the hole expression,
    // nested `$"` read by span (its token keeps only the opener, r2-7-end); hole code that is
    // no literal and no symbol has no hover. The braces belong to the outer literal.
    Token chosen = *found;
    if (chosen.kind == Token::kText && chosen.text.starts_with('$')) {
        Source scan;
        scan.text = analysis.source->text;
        try {
            for (;;) {
                const auto holes = InterpolationHoles(scan, chosen.span.start);
                const auto hole = std::find_if(holes.begin(), holes.end(), [&](const auto& h) {
                    return h.open < offset && offset < h.close;
                });
                if (hole == holes.end()) {
                    break;
                }
                const auto inner = LexInterpolationHole(scan, hole->open + 1, hole->split);
                const auto part = std::find_if(inner.begin(), inner.end(), [&](const Token& t) {
                    return t.kind != Token::kEnd && t.span.start <= offset && offset < t.span.end;
                });
                if (part == inner.end() ||
                    (part->kind != Token::kText && part->kind != Token::kChar)) {
                    return std::nullopt;
                }
                chosen =
                    Token{scan.text.substr(part->span.start, part->span.end - part->span.start),
                          part->span, part->kind};
                if (!chosen.text.starts_with('$')) {
                    break;
                }
            }
        } catch (...) {
            return std::nullopt;
        }
    }
    const Token* at = &chosen;
    Source scratch;
    scratch.text = at->text;
    std::string code, note;
    try {
        if (at->kind == Token::kChar) {
            size_t cursor = 0;
            const auto scalar = ScanCharLiteral(scratch, cursor);
            char hex[16];
            if (at->text.front() == 'b') {
                std::snprintf(hex, sizeof hex, "0x%02X", static_cast<unsigned>(scalar));
                code = at->text + ": u8";
                note = "Byte value " + std::to_string(scalar) + " (" + hex + ").";
            } else {
                std::snprintf(hex, sizeof hex, "U+%04X", static_cast<unsigned>(scalar));
                code = at->text + ": char";
                note = std::string("Unicode scalar ") + hex + " (" + std::to_string(scalar) + ").";
            }
        } else {
            // `$"` / `$"""` interpolated text: decode_text does not read holes, so no byte
            // count; constant holes fold to one static literal (D607), runtime ones are E0901.
            const bool interpolated = at->text.front() == '$';
            // R6a.9g: `b"..."` byte strings hover as `Slice<u8>` with their byte count.
            const bool byte_string = at->text.starts_with("b\"");
            const size_t prefix = interpolated || byte_string ? 1 : 0;
            const Token whole{at->text, {0, at->text.size()}, Token::kText};
            const auto bytes = interpolated  ? std::string()
                               : byte_string ? DecodeByteText(scratch, whole)
                                             : DecodeText(scratch, whole);
            // Long literals are cut (on a UTF-8 boundary, never inside an escape such as
            // `\u{1F600}`) so the hover stays one short line.
            // Raw `"""` text (D561) has no escapes: a `\` there is one plain byte
            // (c-debt-batch2).
            const bool raw = at->text.compare(prefix, 3, "\"\"\"") == 0;
            size_t cut = at->text.size();
            if (cut > 80) {
                cut = 77;
                while (cut > 0 && (static_cast<unsigned char>(at->text[cut]) & 0xc0) == 0x80) {
                    --cut;
                }
                for (size_t i = 0; i < cut && !raw; ++i) {
                    if (at->text[i] != '\\') {
                        continue;
                    }
                    size_t end = i + 2; // `\n`, `\\`, `\"` ...
                    if (i + 1 < at->text.size() && at->text[i + 1] == 'x') {
                        end = i + 4; // `\xNN`
                    }
                    if (i + 1 < at->text.size() && at->text[i + 1] == 'u') {
                        const auto close = at->text.find('}', i);
                        end = close == std::string::npos ? at->text.size() : close + 1;
                    }
                    if (end > cut) {
                        cut = i;
                        break;
                    }
                    i = end - 1;
                }
            }
            // Raw `"""` text (D561): its opening run + first line, so a multi-line literal
            // stays one short line too.
            if (raw) {
                const auto run = std::min(at->text.find_first_not_of('"', prefix) - prefix,
                                          (at->text.size() - prefix) / 2);
                const auto newline = at->text.find('\n');
                cut = std::min({cut, newline == std::string::npos ? at->text.size() : newline});
                while (cut > 0 && (at->text[cut - 1] == '\r' || at->text[cut - 1] == ' ')) {
                    --cut;
                }
                code = cut < at->text.size()
                           ? at->text.substr(0, cut) + "..." + std::string(run, '"')
                           : at->text;
            } else {
                code = cut < at->text.size() ? at->text.substr(0, cut) + "...\"" : at->text;
            }
            code += byte_string ? ": Slice<u8>" : ": StringView";
            const Expr* folded =
                interpolated && analysis.program && !analysis.program->units.empty()
                    ? folded_text(analysis.program->units[0]->module, at->span)
                    : nullptr;
            if (folded) {
                // In a code block: the value may hold backticks (a fence closes only at a line
                // start, and the quoted line starts with `"`).
                note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
                       ", folded: byte_len " + std::to_string(folded->text.size()) +
                       " (UTF-8, static).\n\n```agni\n" + quoted_value(folded->text) + "\n```";
            } else if (interpolated) {
                note = std::string("Interpolated text") + (raw ? " (raw)" : "") +
                       ": constant holes fold to one static literal; runtime holes need a handler "
                       "target such as "
                       "`buf.try_write`.";
            } else if (byte_string) {
                note = "len " + std::to_string(bytes.size()) + " (bytes, static).";
            } else {
                note = "byte_len " + std::to_string(bytes.size()) +
                       (raw ? " (UTF-8, static, raw)." : " (UTF-8, static).");
            }
        }
    } catch (...) {
        return std::nullopt;
    }
    return std::make_pair(at->span, "```agni\n" + code + "\n```\n\n" + note);
}
namespace {
// End of the declaration whose generic parameters start at `from`: the `}` closing its first
// `{` (struct / enum, `braced`) or its first `;` outside brackets (alias). 0 = not found
// (recovered source): the parameters then stay unchecked for hover / tokens.
size_t declaration_end(const std::vector<Token>& tokens, size_t from, bool braced) {
    auto at = std::lower_bound(tokens.begin(), tokens.end(), from,
                               [](const Token& t, size_t offset) { return t.span.start < offset; });
    int depth = 0;
    for (; at != tokens.end() && at->kind != Token::kEnd; ++at) {
        if (at->kind != Token::kSymbol) {
            continue;
        }
        const auto& s = at->text;
        if (s == "{" || s == "(" || s == "[") {
            ++depth;
        } else if (s == "}" || s == ")" || s == "]") {
            if (--depth <= 0 && braced && s == "}") {
                return at->span.end;
            }
        } else if (!braced && s == ";" && depth == 0) {
            return at->span.end;
        }
    }
    return 0;
}
} // namespace
std::vector<GenericSite> generic_sites(const Module& module, const std::vector<Token>& tokens) {
    std::vector<GenericSite> sites;
    const auto add = [&](const std::vector<GenericParam>& params, std::string_view owner,
                         size_t scope_end, bool const_checked = false) {
        for (const auto& param : params) {
            sites.push_back({&param, owner, scope_end, const_checked});
        }
    };
    // The real end, found once per declaration, so hovers past it prune the site (no rescan).
    const auto end_of = [&](const std::vector<GenericParam>& params, bool braced) {
        return params.empty() ? 0 : declaration_end(tokens, params.back().span.end, braced);
    };
    for (const auto& function : module.functions) {
        add(function.generics, function.name, function.body ? function.body->span.end : 0, true);
    }
    for (const auto& structure : module.structures) {
        if (!structure.instance_of) {
            add(structure.generics, structure.name, end_of(structure.generics, true), true);
        }
    }
    for (const auto& enumeration : module.enumerations) {
        if (!enumeration.instance_of) {
            add(enumeration.generics, enumeration.name, end_of(enumeration.generics, true), true);
        }
    }
    // Generic aliases are checked (c5 slice 2, D474): the uses run to the alias's `;`.
    for (const auto& alias : module.aliases) {
        add(alias.generics, alias.name, end_of(alias.generics, false));
    }
    return sites;
}
// Word tokens spelling the parameter after its declaration and up to the fn body's end, not
// after a `.` (a member of that name). Shadowing is impossible: a local cannot be named like
// a type parameter in type position, and value names are lowercase by convention only, so a
// value named `T` would also match (rare; accepted).
std::vector<Span> generic_uses(const std::vector<Token>& tokens, const GenericSite& site) {
    std::vector<Span> uses;
    const auto& param = *site.param;
    if (site.scope_end == 0 || (param.const_type && !site.const_checked)) {
        return uses;
    }
    auto at = std::lower_bound(tokens.begin(), tokens.end(), param.span.end,
                               [](const Token& t, size_t offset) { return t.span.start < offset; });
    for (; at != tokens.end() && at->span.end <= site.scope_end; ++at) {
        if (at->kind == Token::kWord && at->text == param.name &&
            (at == tokens.begin() || std::prev(at)->text != ".")) {
            uses.push_back(at->span);
        }
    }
    return uses;
}
namespace {
// A generic struct / enum name written with arguments (`Pair<u8, u64>`, c5 D471): the
// instance's text (args as written, `, `-joined) and its layout when the checker made it. The
// instance is found by its key suffix `<args>` among the instances of the hovered template;
// args naming a nominal type are written unqualified but keyed qualified, so both sides are
// compared with module prefixes dropped (c-fmt-generics2).
struct InstanceHover {
    std::string text, facts;
};
std::optional<InstanceHover> instance_hover(const Analysis& analysis, size_t offset,
                                            const SymbolReference& found) {
    if ((found.kind != SymbolReference::Structure && found.kind != SymbolReference::Enumeration) ||
        !analysis.program) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& t) { return t.span.end <= offset; });
    if (at == tokens.end() || at->kind != Token::kWord || at + 1 == tokens.end() ||
        at[1].text != "<") {
        return std::nullopt;
    }
    std::string args;
    int depth = 0;
    for (auto t = at + 1; t != tokens.end() && t->kind != Token::kEnd; ++t) {
        const int closes = t->text == ">" ? 1 : t->text == ">>" ? 2 : 0;
        if (t->text == "<") {
            if (depth++ == 0) {
                continue;
            }
        } else if (closes) {
            depth -= closes;
            if (depth < 0) {
                return std::nullopt;
            }
            if (depth == 0) {
                args += std::string(static_cast<size_t>(closes - 1), '>');
                break;
            }
        } else if (t->text == ";" || t->text == "{" || t->text == "(") {
            return std::nullopt; // a comparison, not type arguments
        }
        args += t->text == "," ? ", " : t->text;
    }
    if (depth != 0 || args.empty()) {
        return std::nullopt;
    }
    InstanceHover out{at->text + "<" + args + ">", {}};
    if (at != tokens.begin() &&
        (at[-1].text == "struct" || at[-1].text == "enum" || at[-1].text == "union")) {
        return out; // the template's own header `struct Pair<A, B>`: no instance
    }
    // Nominal args are keyed qualified (`main.Pair<main.Opt<u8>, u32>`) but written bare or as
    // `dep::Opt`: qualify the written args the way the checker keys them (current module's
    // nominal -> `main.Opt`, imported symbol / `alias::Name` -> its unit's module), so `a.Opt`
    // and `b.Opt` instances stay distinct (c-generic-methods; was prefixes dropped both sides).
    const auto& program = *analysis.program;
    const auto& unit = *program.units[0];
    const auto module_of = [&](size_t index) -> const std::string* {
        return index < program.units.size() ? &program.units[index]->module.name : nullptr;
    };
    const auto local_nominal = [&](std::string_view name) {
        const auto named = [&](const auto& d) { return d.name == name && !d.instance_of; };
        return std::ranges::any_of(unit.module.structures, named) ||
               std::ranges::any_of(unit.module.enumerations, named);
    };
    const auto qualified = [&](std::string_view text) {
        std::string out;
        const auto word_char = [](char c) {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
        };
        for (size_t i = 0; i < text.size();) {
            if (!word_char(text[i])) {
                out += text[i++];
                continue;
            }
            size_t end = i;
            while (end < text.size() && word_char(text[end])) {
                ++end;
            }
            const std::string word(text.substr(i, end - i));
            if (text.substr(end, 2) == "::") { // `dep::Opt`: the import alias's module
                const auto alias = unit.imports.find(word);
                const auto* name = alias != unit.imports.end() ? module_of(alias->second) : nullptr;
                out += (name ? *name : word) + ".";
                i = end + 2;
                continue;
            }
            const bool member = !out.empty() && out.back() == '.';
            if (const auto symbol = unit.imported_symbols.find(word);
                !member && symbol != unit.imported_symbols.end() &&
                (symbol->second.kind == Unit::ImportedSymbol::Structure ||
                 symbol->second.kind == Unit::ImportedSymbol::Enumeration)) {
                const auto* name = module_of(symbol->second.unit);
                out += (name ? *name + "." : std::string()) + symbol->second.name;
            } else if (!member && local_nominal(word)) {
                out += unit.module.name + "." + word;
            } else {
                out += word;
            }
            i = end;
        }
        return out;
    };
    const auto suffix = qualified("<" + args + ">");
    const auto matches = [&](const std::string& key, Span template_span) {
        const auto open = key.find('<');
        return template_span.start <= found.declaration.start &&
               found.declaration.end <= template_span.end && open != std::string::npos &&
               open > 0 && std::string_view(key).substr(open) == suffix;
    };
    std::optional<std::string> key;
    if (found.kind == SymbolReference::Structure && program.structures) {
        for (const auto& [name, structure] : *program.structures) {
            if (structure->instance_of && matches(name, structure->instance_of->span)) {
                key = name;
                break;
            }
        }
    } else if (program.enumerations) {
        for (const auto& [name, enumeration] : *program.enumerations) {
            if (enumeration->instance_of && matches(name, enumeration->instance_of->span)) {
                key = name;
                break;
            }
        }
    }
    if (key && program.nominal_layouts) {
        if (const auto layout = program.nominal_layouts->find(*key);
            layout != program.nominal_layouts->end()) {
            out.facts = "Instance `" + out.text + "`: size " + std::to_string(layout->second.size) +
                        ", align " + std::to_string(layout->second.align) + " (" + analysis.target +
                        ")";
        }
    }
    if (out.facts.empty()) {
        out.facts = "Instance `" + out.text + "`.";
    }
    return out;
}
// The generic parameter under `offset`: its declaration or a use (`at`), or the `Name` of a use
// `T.Name` (c-fmt-generics2: `projection` = that word's span, `at` = the `T`).
struct GenericHit {
    GenericSite site;
    const Unit* unit; // declares site.param
    Span at;
    std::optional<Span> projection;
};
std::optional<GenericHit> generic_at(const Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    const auto inside = [&](Span span) { return span.start <= offset && offset < span.end; };
    const auto& unit = *analysis.program->units[0];
    for (const auto& site : generic_sites(unit.module, tokens)) {
        const auto& param = *site.param;
        if (inside(param.span)) {
            return GenericHit{site, &unit, param.span, std::nullopt};
        }
        if (offset < param.span.end || offset >= site.scope_end) {
            continue;
        }
        for (const auto& use : generic_uses(tokens, site)) {
            if (inside(use)) {
                return GenericHit{site, &unit, use, std::nullopt};
            }
            auto next = std::partition_point(tokens.begin(), tokens.end(), [&](const Token& t) {
                return t.span.start < use.end;
            });
            if (next != tokens.end() && next->text == "." && next + 1 != tokens.end() &&
                next[1].kind == Token::kWord && inside(next[1].span)) {
                return GenericHit{site, &unit, use, next[1].span};
            }
        }
    }
    return std::nullopt;
}
// The bound interface of `param` declaring associated type `name`, that `type Name;`
// declaration and the file declaring it; interface null = no bound declares it. This module
// first (bare `Show`), then imported units (`shapes::Show`) (c-static-assert-ed; was units[0]
// only).
struct BoundHit {
    const Interface* interface = nullptr;
    const AssociatedType* type = nullptr;
    std::string file;
};
// The interface a bound / impl path names from `unit`, as the checker resolves it (shared
// exact_unit, c-static-assert-ed3: was a copy): the parser stores `a::b::Show` as `a.b.Show`;
// the prefix is this module's logical name, an import alias or an import path; a bare name =
// this module's. Interfaces are not importable by symbol (E0110), so no imported_symbol step.
std::pair<const Interface*, const Unit*> interface_named(const Program& program, const Unit& unit,
                                                         const std::string& path) {
    const Unit* home = &unit;
    std::string name = path;
    if (const auto dot = path.rfind('.'); dot != std::string::npos) {
        name = path.substr(dot + 1);
        home = exact_unit(program, unit, path.substr(0, dot));
        if (!home) {
            return {nullptr, nullptr};
        }
    }
    for (const auto& interface : home->module.interfaces) {
        if (interface.name == name) {
            return {&interface, home};
        }
    }
    return {nullptr, nullptr};
}
// `declaring` = the unit whose source declares `param` (c-static-assert-ed2 nit: was units[0]).
BoundHit bound_declaring(const Program& program, const Unit& declaring, const GenericParam& param,
                         std::string_view name) {
    for (const auto& bound : param.bounds) {
        const auto [interface, home] = interface_named(program, declaring, bound);
        if (!interface) {
            continue;
        }
        for (const auto& type : interface->types) {
            if (type.name == name) {
                return {interface, &type, home->source->path};
            }
        }
    }
    return {};
}
// IS1 C3: the bytes of the word `name` that follows `keyword` from `from` in `text` (an
// interface's name after `interface`), or an empty span.
Span word_after(const std::string& text, size_t from, std::string_view keyword,
                std::string_view name) {
    const auto word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    for (auto at = text.find(keyword, from); at != std::string::npos;
         at = text.find(keyword, at + 1)) {
        if ((at > 0 && word(text[at - 1])) ||
            word(text[std::min(at + keyword.size(), text.size() - 1)])) {
            continue;
        }
        auto start = at + keyword.size();
        while (start < text.size() && !word(text[start])) {
            ++start;
        }
        if (text.compare(start, name.size(), name) == 0) {
            return {start, start + name.size()};
        }
        return {};
    }
    return {};
}
// The unit whose module holds `interface` (pointer into its interfaces), or null.
const Unit* unit_declaring(const Program& program, const Interface* interface) {
    for (const auto& unit : program.units) {
        const auto& all = unit->module.interfaces;
        if (!all.empty() && &all.front() <= interface && interface <= &all.back()) {
            return unit.get();
        }
    }
    return nullptr;
}
// IS1 C3: `type T.I<A>.Name = X;` -> the `Name` bytes (the word before the first `=`).
Span associated_name_span(const std::string& text, const AssociatedDefinition& definition) {
    const auto end = std::min(definition.span.end, text.size());
    const auto equals = text.find('=', definition.span.start);
    if (equals == std::string::npos || equals >= end) {
        return {};
    }
    auto stop = equals;
    while (stop > definition.span.start &&
           std::isspace(static_cast<unsigned char>(text[stop - 1]))) {
        --stop;
    }
    return {stop - std::min(stop, definition.name.size()), stop};
}
// The interface an associated definition belongs to: its qualifier, else the one conformance
// of its owner in `unit` whose interface declares the name (the checker's short-form rule).
const Interface* associated_interface(const Program& program, const Unit& unit,
                                      const AssociatedDefinition& definition) {
    if (definition.interface) {
        return interface_named(program, unit, definition.interface->name).first;
    }
    const std::string owner = definition.owner.name;
    for (const auto& c : unit.module.conformances) {
        if (std::string(c.target.name) != owner) {
            continue;
        }
        const auto* interface = interface_named(program, unit, c.interface_type.name).first;
        if (interface &&
            std::any_of(interface->types.begin(), interface->types.end(),
                        [&](const AssociatedType& t) { return t.name == definition.name; })) {
            return interface;
        }
    }
    return nullptr;
}
// The `fn T.m` methods meeting requirement `requirement` of `owner` in every unit: statement
// (`u32 impl I;`, D715) methods through Function::conformance_statement,
// list conformances (`struct S impl I`) through Program::conformance_methods (IS1 C3).
std::vector<Location> requirement_methods(const Program& program, const Interface& owner,
                                          const Function& requirement) {
    std::vector<Location> out;
    std::set<std::pair<std::string, size_t>> seen;
    const auto add = [&](const Unit& unit, const Function& function) {
        const auto described = describe(unit, function);
        if (!seen.emplace(described.target, described.declaration.start).second) {
            return;
        }
        Location where;
        where.file = described.target;
        where.bytes = described.declaration;
        out.push_back(std::move(where));
    };
    const auto suffix = "." + requirement.name;
    for (const auto& unit : program.units) {
        for (const auto& function : unit->module.functions) {
            if (!function.conformance_statement || !function.name.ends_with(suffix) ||
                *function.conformance_statement >= unit->module.statement_records.size()) {
                continue;
            }
            const auto& record = unit->module.statement_records[*function.conformance_statement];
            if (interface_named(program, *unit, record.interface_type.name).first == &owner) {
                add(*unit, function);
            }
        }
    }
    for (const auto& [key, value] : program.conformance_methods) {
        if (std::get<0>(key) != &owner || std::get<3>(key) != requirement.name || !value.first) {
            continue;
        }
        for (const auto& unit : program.units) {
            const auto& functions = unit->module.functions;
            if (!functions.empty() && value.first >= &functions.front() &&
                value.first <= &functions.back()) {
                add(*unit, *value.first);
                break;
            }
        }
    }
    return out;
}
// IS1 C3: the requirement(s) `function` meets, as `Drawable.draw` texts: a list conformance's
// method (Program::conformance_methods) or a statement method.
std::vector<std::string> satisfied_requirements(const Program& program, const Unit& unit,
                                                const Function& function) {
    std::vector<std::string> out;
    if (function.conformance_statement &&
        *function.conformance_statement < unit.module.statement_records.size()) {
        const auto& record = unit.module.statement_records[*function.conformance_statement];
        if (const auto* interface =
                interface_named(program, unit, record.interface_type.name).first) {
            out.push_back(interface->name + "." +
                          function.name.substr(function.name.rfind('.') + 1));
        }
    }
    for (const auto& [key, value] : program.conformance_methods) {
        if (value.first == &function && std::get<0>(key)) {
            auto text = std::get<0>(key)->name + "." + std::get<3>(key);
            if (std::find(out.begin(), out.end(), text) == out.end()) {
                out.push_back(std::move(text));
            }
        }
    }
    return out;
}
// IS1 C3 sites with no SymbolReference: a conformance list item / statement interface
// (`struct S impl Drawable`, `u32 impl Hash;`), the name of `type T[.I<A>].Name = X;` and an
// interface requirement's name. `targets` = what go-to-definition offers (declaration first).
struct ConformanceSite {
    Span at;
    std::string note;
    std::vector<Location> targets;
    bool requirement = false; // targets = the requirement, then every method meeting it
};
std::string interface_summary(const Interface& interface) {
    // R5.7b (D840): an `unsafe interface` says so (implementing it is the unsafe act).
    std::string text = std::string("```agni\n") + (interface.unsafe_interface ? "unsafe " : "") +
                       "interface " + interface.name + "\n```";
    std::string needs;
    for (const auto& type : interface.types) {
        needs += (needs.empty() ? "" : ", ") + std::string("`type ") + type.name + "`";
    }
    for (const auto& requirement : interface.requirements) {
        needs += (needs.empty() ? "" : ", ") + std::string("`fn ") + requirement.name + "`";
    }
    return needs.empty() ? text : text + "\n\nRequires " + needs + ".";
}
std::optional<ConformanceSite> conformance_site(const Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& program = *analysis.program;
    const auto& unit = *program.units[0];
    const auto& text = analysis.source->text;
    const auto contains = [&](Span span) { return span.start <= offset && offset < span.end; };
    const auto interface_location = [&](const Interface& interface, const Unit& home) {
        Location where;
        where.file = home.source->path;
        where.bytes =
            word_after(home.source->text, interface.span.start, "interface", interface.name);
        if (where.bytes.end == 0) {
            where.bytes = interface.span;
        }
        return where;
    };
    for (const auto& c : unit.module.conformances) {
        // The interface path only (is1-c3 review): a type argument (`T` in `impl Into<T>`)
        // is the generic site's / a type reference's, not the interface's.
        Span path = c.interface_span;
        if (const auto open = text.find('<', path.start);
            open != std::string::npos && open < path.end) {
            path.end = open;
        }
        if (!contains(path)) {
            continue;
        }
        const auto [interface, home] = interface_named(program, unit, c.interface_type.name);
        if (!interface) {
            return std::nullopt;
        }
        ConformanceSite site{path, interface_summary(*interface), {}};
        site.note += "\n\n`" + display_type(c.target) + "` conforms to `" +
                     display_type(c.interface_type) + "`" +
                     (c.statement ? " (statement)." : " (declaration list).");
        site.targets.push_back(interface_location(*interface, *home));
        return site;
    }
    for (const auto& definition : unit.module.associated_definitions) {
        const auto name = associated_name_span(text, definition);
        if (!contains(name)) {
            continue;
        }
        const auto* interface = associated_interface(program, unit, definition);
        const auto resolved = definition.resolved ? definition.resolved : definition.type;
        // The head as spelled (is1-c3 review): `Holder.Item`, `u32.Show.Item`, not the
        // internal `main.Holder` nor a dropped `.I<A>` qualifier.
        std::string head = definition.name;
        if (const auto keyword = text.find("type", definition.span.start);
            keyword != std::string::npos && keyword + 4 < name.start) {
            auto from = keyword + 4;
            while (from < name.start && std::isspace(static_cast<unsigned char>(text[from]))) {
                ++from;
            }
            head = text.substr(from, name.end - from);
        }
        ConformanceSite site{
            name, "```agni\ntype " + head + " = " + display_type(*resolved) + "\n```", {}};
        if (!interface) {
            site.note += "\n\nNo conformance of `" + display_type(definition.owner) +
                         "` declares `" + definition.name + "`.";
            return site;
        }
        site.note += "\n\nAssociated type `" + definition.name + "` of `" +
                     display_type(definition.owner) + "` for `" + interface->name + "`.";
        const auto* home = unit_declaring(program, interface);
        for (const auto& type : interface->types) {
            if (type.name == definition.name && home) {
                Location where;
                where.file = home->source->path;
                where.bytes = type.span;
                site.targets.push_back(std::move(where));
            }
        }
        return site;
    }
    for (const auto& interface : unit.module.interfaces) {
        for (const auto& requirement : interface.requirements) {
            const auto at = describe(unit, requirement).declaration;
            if (!contains(at)) {
                continue;
            }
            const auto methods = requirement_methods(program, interface, requirement);
            ConformanceSite site{at,
                                 "```agni\n" + interface.name + "." + requirement.name +
                                     "\n```\n\nRequirement `" + requirement.name +
                                     "` of interface `" + interface.name + "`, met by " +
                                     std::to_string(methods.size()) +
                                     (methods.size() == 1 ? " method." : " methods."),
                                 {}};
            Location self;
            self.file = unit.source->path;
            self.bytes = at;
            site.targets.push_back(std::move(self));
            site.targets.insert(site.targets.end(), methods.begin(), methods.end());
            site.requirement = true;
            return site;
        }
    }
    return std::nullopt;
}
// `T.Name` hover (c-fmt-generics2): the projection, the bound interface declaring `Name` and,
// per conformance to it in this module, the type the checker resolved `Name` to. A name no bound
// declares (a typo `T.Itme`, a method) says so instead (c-generic-methods).
std::string projection_hover(const Program& program, const Unit& declaring,
                             const GenericParam& param, std::string_view owner,
                             const std::string& name) {
    const std::string code = "```agni\n" + param.name + "." + name + "\n```\n\n";
    const auto bound = bound_declaring(program, declaring, param, name).interface;
    if (!bound) {
        return code + "Unknown associated type `" + name + "`: no bound of type parameter `" +
               param.name + "` of `" + std::string(owner) + "` declares it" +
               (param.bounds.empty() ? " (no bound)." : ".");
    }
    std::string text = code + "Associated type `" + name + "` of type parameter `" + param.name +
                       "` of `" + std::string(owner) + "`, declared by bound `" + bound->name +
                       "`.";
    std::string instances;
    for (const auto& unit : program.units) {
        for (const auto& record : unit->module.statement_records) {
            // Same interface, not just the same last name (c-static-assert-ed review nit).
            if (interface_named(program, *unit, record.interface_type.name).first != bound) {
                continue;
            }
            for (const auto& type : record.types) {
                const auto& resolved = type.resolved ? type.resolved : type.type;
                if (type.name == name && resolved) {
                    instances += "\n- `" + display_type(record.target) + "`: `" +
                                 display_type(*resolved) + "`";
                }
            }
        }
    }
    // IS1 C3: list conformances' `type T.Name = X;` (statement ones are conformance types above).
    for (const auto& unit : program.units) {
        for (const auto& definition : unit->module.associated_definitions) {
            if (definition.statement || definition.name != name ||
                associated_interface(program, *unit, definition) != bound) {
                continue;
            }
            const auto& resolved = definition.resolved ? definition.resolved : definition.type;
            instances +=
                "\n- `" + display_type(definition.owner) + "`: `" + display_type(*resolved) + "`";
        }
    }
    return instances.empty() ? text : text + "\n\nPer conformance:" + instances;
}
} // namespace
// A generic parameter's name (D559): `T: Hash + Eq` / `const N: usize` and its status; a use
// inside its fn hovers the same (D468); `T.Name` hovers the projection (c-fmt-generics2).
std::optional<std::pair<Span, std::string>> Server::generic_site(Analysis& analysis,
                                                                 size_t offset) {
    const auto hit = generic_at(analysis, offset);
    if (!hit) {
        return std::nullopt;
    }
    const auto& site = hit->site;
    const auto& param = *site.param;
    const Span at = hit->at;
    if (hit->projection) {
        const auto& source = analysis.source->text;
        const auto name =
            source.substr(hit->projection->start, hit->projection->end - hit->projection->start);
        return std::make_pair(
            *hit->projection,
            projection_hover(*analysis.program, *hit->unit, param, site.owner, std::string(name)));
    }
    {
        std::string code;
        if (param.const_type) {
            code = "const " + param.name + ": " + display_type(*param.const_type);
        } else {
            code = (param.linear ? "linear " : "") + param.name; // D-C216 prefix
            for (size_t i = 0; i < param.bounds.size(); ++i) {
                code += (i ? " + " : ": ") + param.bounds[i];
            }
        }
        const bool checked = site.scope_end != 0 && (!param.const_type || site.const_checked);
        return std::make_pair(at, "```agni\n" + code + "\n```\n\n" +
                                      (param.const_type ? "Const parameter" : "Type parameter") +
                                      " of `" + std::string(site.owner) +
                                      (checked ? "`." : "`. Not checked yet (E0901)."));
    }
}
namespace {
// The text between `<` at `open` and its matching `>` split at top-level commas (`u8, u64` ->
// {"u8", "u64"}); empty when unbalanced.
std::vector<std::string> split_type_args(std::string_view text, size_t open) {
    std::vector<std::string> args;
    std::string current;
    int depth = 0;
    for (size_t i = open; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '<' && depth++ == 0) {
            continue;
        }
        if (c == '>' && --depth == 0) {
            args.push_back(current);
            return args;
        }
        if (c == ',' && depth == 1) {
            args.push_back(current);
            current.clear();
            continue;
        }
        if (!(c == ' ' && current.empty())) {
            current += c;
        }
    }
    return {};
}
// `p.swap(..)` / `Pair<u8, u64>.make(..)` on a method of a generic struct (c5 slice 3, D476):
// the signature with the receiver instance's args substituted for the template's params, as
// `Pair<u8, u64>.swap(self: main::Pair<u8, u64>, x: u64): ...` (c-generic-methods). The args
// come from the written `<..>` before `.m` or from the receiver local's / field's type.
template <typename Resolve>
std::optional<std::string> method_instance_note(const Analysis& analysis,
                                                const SymbolReference& found, Resolve&& resolve) {
    if ((found.kind != SymbolReference::Function && found.kind != SymbolReference::Method) ||
        !analysis.program) {
        return std::nullopt;
    }
    const auto line = found.detail.substr(found.detail.rfind('\n') + 1);
    if (!line.starts_with("fn ")) {
        return std::nullopt;
    }
    // `fn Pair.map<U>(..)` -> `Pair.map` (the method's own generic list is no part of the name).
    auto name = line.substr(3, line.find('(') - 3);
    name = name.substr(0, name.find('<'));
    const Function* method = nullptr;
    for (const auto& unit : analysis.program->units) {
        if (unit->source->path != found.target) {
            continue;
        }
        for (const auto& function : unit->module.functions) {
            if (function.owner_generics > 0 && function.name == name &&
                function.span.start <= found.declaration.start &&
                found.declaration.end <= function.span.end) {
                method = &function;
            }
        }
    }
    if (!method || method->generics.size() < method->owner_generics) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    auto at = std::partition_point(tokens.begin(), tokens.end(),
                                   [&](const Token& t) { return t.span.end <= found.span.start; });
    if (at == tokens.end() || at - tokens.begin() < 2 || at[-1].text != ".") {
        return std::nullopt;
    }
    const auto& text = analysis.source->text;
    std::vector<std::string> args;
    if (at[-2].text == ">" || at[-2].text == ">>") {
        int depth = 0; // walk back to the `<` matching the `>` before `.m`
        for (auto t = at - 2;; --t) {
            depth += t->text == ">" ? 1 : t->text == ">>" ? 2 : t->text == "<" ? -1 : 0;
            if (depth == 0) {
                args = split_type_args(text, t->span.start);
                break;
            }
            if (t == tokens.begin() || t->text == ";" || t->text == "{") {
                return std::nullopt;
            }
        }
    } else if (at[-2].kind == Token::kWord) {
        const auto receiver = resolve(at[-2].span.start);
        if (!receiver || (receiver->kind != SymbolReference::Local &&
                          receiver->kind != SymbolReference::Field)) {
            return std::nullopt;
        }
        const auto type_line = receiver->detail.substr(receiver->detail.rfind('\n') + 1);
        const auto colon = type_line.find(": ");
        const auto open = colon == std::string::npos ? colon : type_line.find('<', colon);
        if (open != std::string::npos) {
            args = split_type_args(type_line, open);
        }
    }
    if (args.size() != method->owner_generics) {
        return std::nullopt;
    }
    const auto is_word = [](char c) {
        return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
    };
    std::string signature;
    const auto rest = line.substr(line.find('('));
    for (size_t i = 0; i < rest.size();) {
        if (!is_word(rest[i])) {
            signature += rest[i++];
            continue;
        }
        size_t end = i;
        while (end < rest.size() && is_word(rest[end])) {
            ++end;
        }
        const auto word = rest.substr(i, end - i);
        const bool member = i > 0 && (rest[i - 1] == '.' || rest[i - 1] == ':');
        std::string replaced = word;
        for (size_t g = 0; g < method->owner_generics && !member; ++g) {
            if (method->generics[g].name == word) {
                replaced = args[g];
            }
        }
        signature += replaced;
        i = end;
    }
    const auto dot = name.rfind('.');
    std::string owner = name.substr(0, dot) + "<";
    for (size_t g = 0; g < args.size(); ++g) {
        owner += (g ? ", " : "") + args[g];
    }
    return "At this call: `" + owner + ">" + name.substr(dot) + signature + "`";
}
} // namespace
// c-static-assert-ed3: `memory::size_of<T>()` / `align_of<T>()` / `offset_of<T>(.f)` hover the
// usize the checker folded for the current target (one layout walker, D666); `static_assert`
// hovers that its condition held (a failing one shows its E0835 diagnostic instead).
std::optional<std::pair<Span, std::string>> Server::layout_site(Analysis& analysis, size_t offset) {
    if (!analysis.program || analysis.program->units.empty()) {
        return std::nullopt;
    }
    const auto& tokens = analysis.layout.tokens;
    const auto at = std::partition_point(
        tokens.begin(), tokens.end(), [&](const Token& token) { return token.span.end <= offset; });
    if (at == tokens.end() || at->span.start > offset || at->kind != Token::kWord) {
        return std::nullopt;
    }
    const auto& word = at->text;
    const bool assertion = word == "static_assert";
    if (!assertion && word != "size_of" && word != "align_of" && word != "offset_of") {
        return std::nullopt;
    }
    const Expr* best = nullptr;
    each_expr(analysis.program->units[0]->module, [&](const Expr& e) {
        if (e.span.start > at->span.start || e.span.end < at->span.end ||
            (best && best->span.end - best->span.start <= e.span.end - e.span.start)) {
            return;
        }
        // The checker tags each folded query (layout_query): offset_of becomes an Integer
        // (args gone); size_of / align_of stay a PointerMethod (a generic `T` is answered per
        // instance, no constant); a held assertion = `true`.
        const bool match = assertion ? e.kind == Expr::Boolean && e.span.start == at->span.start
                           : word == "offset_of"
                               ? e.layout_query && e.kind == Expr::Integer
                               : e.layout_query && e.kind == Expr::PointerMethod && e.text == word;
        if (match) {
            best = &e;
        }
    });
    if (!best) {
        return std::nullopt;
    }
    const auto& text = analysis.source->text;
    auto code = text.substr(best->span.start, best->span.end - best->span.start);
    if (const auto newline = code.find('\n'); newline != std::string::npos || code.size() > 80) {
        size_t cut = std::min<size_t>(newline, 77);
        // Never inside a UTF-8 scalar (an identifier or message with multi-byte characters).
        while (cut > 0 && cut < code.size() &&
               (static_cast<unsigned char>(code[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        code = code.substr(0, cut) + "...";
    }
    std::string note;
    if (assertion) {
        note = "Static assertion: the condition holds for target '" + analysis.target +
               "' (checked at compile time, no code).";
    } else if (best->constant) {
        note = "`usize` constant **" + std::to_string(static_cast<uint64_t>(*best->constant)) +
               "** for target '" + analysis.target + "' (" +
               (word == "size_of"    ? "alloc size"
                : word == "align_of" ? "ABI alignment"
                                     : "byte offset of the field path") +
               ").";
    } else {
        note = "`usize`: answered per instance (the type is a generic parameter; each "
               "instance is laid out when lowered).";
    }
    return std::make_pair(best->span, "```agni\n" + code + "\n```\n\n" + note);
}
Json Server::hover(Document& document, const Json& params) {
    if (auto ui = project_request(document, params, NavigationKind::kHover)) {
        return std::move(*ui);
    }
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.Get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    const auto explained = diagnostic_hover(*analysis, *offset); // D264
    if (!found) {
        // No symbol here: a diagnostic's explain text (D264), else the systems notes (D262): the
        // heap size a `new` allocates, or an item compiled out for the target.
        Span at;
        std::string note;
        if (const auto conformed = conformance_site(*analysis, *offset); conformed) {
            // IS1 C3: list item / statement interface, `type T.Name`, requirement name.
            at = conformed->at;
            note = conformed->note + (explained ? "\n\n---\n\n" + explained->second : "");
        } else if (const auto generic = generic_site(*analysis, *offset); generic) {
            // The parameter first; the E0901 explain text (first parameter) after it.
            at = generic->first;
            note = generic->second + (explained ? "\n\n---\n\n" + explained->second : "");
        } else if (const auto flagged = explained ? builtin_site(*analysis, *offset) : std::nullopt;
                   flagged) {
            // A builtin under a diagnostic (e.g. `i32` in a runtime `$"` hole, E0901): its doc
            // first, the explain text after it (like a generic parameter).
            at = flagged->first;
            note = flagged->second + "\n\n---\n\n" + explained->second;
        } else if (explained) {
            at = explained->first;
            note = explained->second;
        } else if (const auto layout = layout_site(*analysis, *offset); layout) {
            at = layout->first;
            note = layout->second;
        } else if (const auto site = new_site(*analysis, *offset); site) {
            at = site->first;
            note = site->second;
        } else if (const auto builtin = builtin_site(*analysis, *offset); builtin) {
            at = builtin->first;
            note = builtin->second;
        } else if (const auto literal = literal_site(*analysis, *offset); literal) {
            at = literal->first;
            note = literal->second;
        } else if (const auto ua = user_annotation_site(*analysis, *offset, true); ua) {
            at = ua->first;
            note = "Evaluated annotation: `" + ua->second + "`" +
                   (explained ? "\n\n---\n\n" + explained->second : "");
        } else {
            for (const auto& span : analysis->inactive) {
                if (span.start <= *offset && *offset < span.end) {
                    at = span;
                    note = "Inactive: compiled out for target '" + analysis->target + "'.";
                    break;
                }
            }
        }
        if (note.empty()) {
            return {};
        }
        return Json::Object()
            .Set("contents", Json::Object()
                                 .Set("kind", Json::String("markdown"))
                                 .Set("value", Json::String(note)))
            .Set("range", lines.range(at, utf8));
    }
    // A method of a generic struct at a call site: the instance's signature (c-generic-methods).
    const auto instance_call = method_instance_note(
        *analysis, *found, [&](size_t at) { return resolve_at(*analysis, at); });
    auto detail = std::move(found->detail);
    // `///` lines above the declaration (D234), after the code block; not for a local.
    std::string documentation;
    if (found->kind != SymbolReference::Local &&
        found->declaration.end > found->declaration.start) {
        if (const auto* owner = unit_text(*analysis, found->target)) {
            Docs docs;
            documentation = docs(*owner, found->declaration);
        }
    }
    // D7.4 (L7.6): ownership metadata (receiver view, borrow origin, Caps + failing path,
    // closure captures, live-across-await, allocation marker) sits after systems layout/value
    // and before doc comments.
    const auto systems = systems_block(*analysis, *found);
    if (auto ownership = ownership_hover_notes(*analysis, *found, systems); !ownership.empty()) {
        documentation = ownership + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // Systems block (D262): layout / constant value / `@target` state, between code and docs.
    if (!systems.empty()) {
        documentation = systems + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    if (const auto evaluated = user_annotation_value(*analysis, *offset)) {
        const std::string line = "Evaluated annotation: `" + *evaluated + "`";
        documentation = line + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // `Pair<u8, u64>` (c5): the instance's text in the code block, its layout first.
    if (const auto instance = instance_hover(*analysis, *offset, *found)) {
        const auto name = instance->text.substr(0, instance->text.find('<'));
        if (detail.ends_with(name)) {
            detail += instance->text.substr(name.size());
        }
        if (!instance->facts.empty()) {
            documentation = instance->facts + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
    // c-raw-mem-ed4: `Self` (D482) / `drop fn Holder` (D480): what the owner word stands for.
    if (const auto word = owner_word(*analysis, *offset);
        word && found->span.start == word->span.start &&
        (found->kind == SymbolReference::Structure ||
         found->kind == SymbolReference::Enumeration)) {
        std::string owner_params;
        const auto& text = analysis->source->text;
        if (found->target == analysis->source->path && found->declaration.end < text.size() &&
            text[found->declaration.end] == '<') {
            // The `>` matching the list's `<`: a nested bound (`<T: Show<u8>>`) keeps its
            // own `>` (c-debt-batch2). Parser tokens (c-debt-batch3): comments are no tokens; a
            // declaration list keeps a nested `>>` joined, so each leading `>` closes one level.
            auto close = std::string::npos;
            const auto limit = std::min(text.size(), found->declaration.end + 201);
            const auto& lexed = analysis->layout.tokens;
            size_t depth = 0;
            for (auto t = std::partition_point(lexed.begin(), lexed.end(),
                                               [&](const crux::Token& token) {
                                                   return token.span.start < found->declaration.end;
                                               });
                 t != lexed.end() && t->span.start < limit && close == std::string::npos; ++t) {
                if (t->kind != crux::Token::kSymbol) {
                    continue;
                }
                if (t->text == "<") {
                    ++depth;
                }
                // `>=` / `>>=` in a default (`<N: usize = A >= B>`) compare, never close.
                if (t->text.find_first_not_of('>') != std::string::npos) {
                    continue;
                }
                for (size_t i = 0; i < t->text.size() && t->text[i] == '>' && depth > 0; ++i) {
                    if (--depth == 0) {
                        close = t->span.start + i;
                        break;
                    }
                }
            }
            if (close != std::string::npos) {
                owner_params =
                    text.substr(found->declaration.end, close + 1 - found->declaration.end);
            }
        }
        const auto note = owner_word_note(*word, owner_params);
        documentation = note + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // IS1 C3: `fn T.m` meeting a requirement says which (`satisfies Drawable.draw`).
    // L5.4: derived contract card (`alloc`, `panics`, `blocks`, `thread`) for hovered functions.
    if (analysis->program &&
        (found->kind == SymbolReference::Method || found->kind == SymbolReference::Function)) {
        std::string met;
        std::optional<doc::ContractCard> hovered_contract;
        for (const auto& unit : analysis->program->units) {
            if (unit->source->path != found->target) {
                continue;
            }
            for (const auto& function : unit->module.functions) {
                const auto at = describe(*unit, function).declaration;
                if (at.start != found->declaration.start || at.end != found->declaration.end) {
                    continue;
                }
                if (!hovered_contract && function.public_symbol) {
                    hovered_contract = doc::DeriveContract(*analysis->program, *unit, function);
                }
                for (const auto& text :
                     satisfied_requirements(*analysis->program, *unit, function)) {
                    met += (met.empty() ? "" : ", ") + ("`" + text + "`");
                }
            }
            if (!hovered_contract) {
                for (const auto& iface : unit->module.interfaces) {
                    if (!iface.public_symbol) {
                        continue;
                    }
                    for (const auto& req : iface.requirements) {
                        const auto at = describe(*unit, req).declaration;
                        if (at.start == found->declaration.start &&
                            at.end == found->declaration.end) {
                            auto card = doc::DeriveSignatureContract(*analysis->program, req);
                            if (iface.name == "Allocator") {
                                card.alloc = doc::ContractLevel::kMay;
                            } else if (iface.name == "Read" || iface.name == "Write" ||
                                       iface.name == "Flush" || iface.name == "Seek") {
                                card.blocks = doc::ContractLevel::kMay;
                                card.panics = doc::ContractLevel::kMay;
                            } else if (iface.name != "Eq" && iface.name != "Order" &&
                                       iface.name != "Hash" && iface.name != "Describe" &&
                                       iface.name != "Copy" && iface.name != "Operation") {
                                card.panics = doc::ContractLevel::kMay;
                            }
                            hovered_contract = card;
                            break;
                        }
                    }
                    if (hovered_contract) {
                        break;
                    }
                }
            }
        }
        if (hovered_contract) {
            const std::string line = "Contract: " + doc::ContractSummaryText(*hovered_contract);
            documentation = line + (documentation.empty() ? "" : "\n\n" + documentation);
        }
        if (!met.empty()) {
            documentation =
                "Satisfies " + met + "." + (documentation.empty() ? "" : "\n\n" + documentation);
        }
    }
    // R6a.9e slice 2 (D790): an item of a `[c-import.*]` synthetic package (id `c_import_<root>`)
    // says it is a C binding and from which header (bind-c's banner line names it).
    if (analysis->program) {
        for (const auto& unit : analysis->program->units) {
            if (unit->source->path != found->target || !unit->package_id.starts_with("c_import_")) {
                continue;
            }
            const auto& text = unit->source->text;
            const auto cli = tool_name;
            std::string marker = "C import (" + std::string(cli) + " bind-c).";
            constexpr auto prefix = bind_c::banner_agni;
            const auto start = prefix.size() + bind_c::banner_from.size();
            if (text.starts_with(prefix) &&
                text.compare(prefix.size(), bind_c::banner_from.size(), bind_c::banner_from) == 0) {
                const auto end = text.find(bind_c::banner_end, start);
                if (end != std::string::npos && end - start <= 256) {
                    marker = "C import from `" + text.substr(start, end - start) + "` (" +
                             std::string(cli) + " bind-c).";
                }
            }
            if (!documentation.empty()) {
                marker += "\n\n";
                marker += documentation;
            }
            documentation = std::move(marker);
            break;
        }
    }
    if (instance_call) {
        documentation = *instance_call + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    if (!found->deref_note.empty()) {
        documentation = found->deref_note + (documentation.empty() ? "" : "\n\n" + documentation);
    }
    // The 64 KiB response cap covers the documentation too, so the code block gives way.
    if (explained) { // the error under the name: explain text after the symbol's own docs
        documentation +=
            (documentation.empty() ? "" : "\n\n") + std::string("---\n\n") + explained->second;
    }
    const auto budget = max_hover_bytes - std::min(documentation.size(), max_hover_bytes);
    if (detail.size() > budget) {
        // Response cap: cut on a UTF-8 boundary and say so inside the block.
        size_t cut = budget;
        while (cut > 0 && (static_cast<unsigned char>(detail[cut]) & 0xc0) == 0x80) {
            --cut;
        }
        detail.resize(cut);
        detail += "\n// ... hover truncated at " + std::to_string(max_hover_bytes) + " bytes";
    }
    return Json::Object()
        .Set("contents",
             Json::Object()
                 .Set("kind", Json::String("markdown"))
                 .Set("value", Json::String("```agni\n" + detail + "\n```" +
                                            (documentation.empty() ? "" : "\n\n" + documentation))))
        .Set("range", lines.range(found->span, utf8));
}
namespace {
// The conformance methods (`fn X.m` for `X impl I`) implementing the interface requirement `found`
// names (its declaration), in every unit; empty when `found` is not a requirement
// (c-static-assert-ed4).
std::vector<Location> interface_impl_methods(const std::optional<Program>& program,
                                             const SymbolReference& found) {
    std::vector<Location> out;
    if (!program || found.kind != SymbolReference::Function) {
        return out;
    }
    const Interface* owner = nullptr;
    const Function* requirement = nullptr;
    for (const auto& unit : program->units) {
        if (unit->source->path != found.target) {
            continue;
        }
        for (const auto& interface : unit->module.interfaces) {
            for (const auto& r : interface.requirements) {
                const auto at = describe(*unit, r).declaration;
                if (at.start == found.declaration.start && at.end == found.declaration.end) {
                    owner = &interface;
                    requirement = &r;
                }
            }
        }
    }
    if (!requirement) {
        return out;
    }
    return requirement_methods(*program, *owner, *requirement);
}
} // namespace
std::vector<Location> Server::requirement_sites(const Analysis& analysis, size_t offset,
                                                const SymbolReference* found) const {
    if (found) {
        auto methods = interface_impl_methods(analysis.program, *found);
        if (methods.empty()) {
            return methods;
        }
        Location self;
        self.file = found->target;
        self.bytes = found->declaration;
        methods.insert(methods.begin(), std::move(self));
        return methods;
    }
    if (auto site = conformance_site(analysis, offset); site && site->requirement) {
        return std::move(site->targets);
    }
    return {};
}
Json Server::definition(Document& document, const Json& params) {
    if (auto ui = project_request(document, params, NavigationKind::kDefinition)) {
        return std::move(*ui);
    }
    auto* analysis = current(document);
    if (!analysis) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.Get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    if (!found) {
        // IS1 C3: a list item / statement interface -> the interface; `type T.Name` -> the
        // interface's `type Name;`; a requirement name -> itself + every method meeting it.
        if (const auto conformed = conformance_site(*analysis, *offset)) {
            if (conformed->targets.empty()) {
                return {};
            }
            if (conformed->targets.size() == 1) {
                return location(*analysis, conformed->targets.front());
            }
            auto all = Json::Array();
            for (const auto& where : conformed->targets) {
                all.Push(location(*analysis, where));
            }
            return all;
        }
        // A generic parameter use (fn / struct / enum / alias; `T` of `T.Name` too) -> its
        // declaration in this file (c-fmt-generics2); `Name` of `T.Name` -> the bound
        // interface's `type Name;` (c-generic-methods).
        if (const auto hit = generic_at(*analysis, *offset)) {
            Location where;
            where.file = analysis->source->path;
            where.bytes = hit->site.param->span;
            if (hit->projection) {
                const auto& text = analysis->source->text;
                const auto name = std::string_view(text).substr(
                    hit->projection->start, hit->projection->end - hit->projection->start);
                const auto bound =
                    bound_declaring(*analysis->program, *hit->unit, *hit->site.param, name);
                if (!bound.type) {
                    return {};
                }
                where.file = bound.file;
                where.bytes = bound.type->span;
            }
            return location(*analysis, where);
        }
        return {};
    }
    if (found->target.empty()) {
        return {};
    }
    Location where;
    where.file = found->target;
    where.bytes = found->declaration;
    // A bound call (`x.m()` on `T: I`) links to I's requirement `fn m`; every conformance
    // method `X.m` follows it, so the editor offers those methods too (D-C98).
    const auto impls = interface_impl_methods(analysis->program, *found);
    if (impls.empty()) {
        return location(*analysis, where);
    }
    auto all = Json::Array().Push(location(*analysis, where));
    for (const auto& impl : impls) {
        all.Push(location(*analysis, impl));
    }
    return all;
}
namespace {
bool type_word_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':';
}
// The spelled type of a hover detail: `let x: T`, `Struct.field: T`, `const N: T`, or the result
// of `fn f(...): T`; empty when there is none (a void function, a name that is no value).
std::string detail_type(const SymbolReference& found) {
    auto line = found.detail.substr(found.detail.rfind('\n') + 1);
    switch (found.kind) {
    case SymbolReference::Local:
    case SymbolReference::Field:
    case SymbolReference::Constant: {
        const auto colon = line.find(": ");
        return colon == std::string::npos ? std::string() : line.substr(colon + 2);
    }
    case SymbolReference::Function:
    case SymbolReference::Method: {
        const auto open = line.find('(');
        if (open == std::string::npos) {
            return {};
        }
        size_t depth = 0, at = open;
        for (; at < line.size(); ++at) {
            depth += line[at] == '(';
            depth -= line[at] == ')';
            if (depth == 0) {
                break;
            }
        }
        const auto rest = line.substr(std::min(at + 1, line.size()));
        return rest.starts_with(": ") ? rest.substr(2) : std::string();
    }
    default:
        return {};
    }
}
} // namespace
// D278: the declaration of the structure / enumeration a value's type names (the first one inside
// a reference, owner, optional or `Result`); a type name itself goes to its own declaration.
Json Server::type_definition(Document& document, const Json& params) {
    auto* analysis = current(document);
    if (!analysis || !analysis->program) {
        return {};
    }
    const LineIndex lines(analysis->source->text);
    const auto offset = lines.offset(params.Get("position"), utf8);
    if (!offset) {
        return {};
    }
    auto found = resolve_at(*analysis, *offset);
    if (!found) {
        return {};
    }
    Location where;
    if (found->kind == SymbolReference::Structure || found->kind == SymbolReference::Enumeration ||
        found->kind == SymbolReference::Alias) {
        where.file = found->target;
        where.bytes = found->declaration;
        return found->target.empty() ? Json() : location(*analysis, where);
    }
    const auto type = detail_type(*found);
    auto& program = *analysis->program;
    if (type.empty() || !program.structures || !program.enumerations) {
        return {};
    }
    for (size_t at = 0; at < type.size();) {
        if (!type_word_char(type[at])) {
            ++at;
            continue;
        }
        auto end = at;
        while (end < type.size() && type_word_char(type[end])) {
            ++end;
        }
        const auto word = type.substr(at, end - at);
        at = end;
        std::string module, name;
        for (const auto& [key, structure] : *program.structures) {
            if (structure->tuple) {
                continue;
            }
            if (display_name(key) == word) {
                module = structure->module_name;
                name = key.substr(module.size() + 1);
            }
        }
        for (const auto& [key, enumeration] : *program.enumerations) {
            if (module.empty() && display_name(key) == word) {
                module = enumeration->module_name;
                name = key.substr(module.size() + 1);
            }
        }
        if (module.empty()) {
            continue;
        }
        for (size_t unit = 0; unit < program.units.size(); ++unit) {
            if (program.units[unit]->module.name != module) {
                continue;
            }
            if (const auto type_reference = resolve_type_reference(program, unit, name);
                type_reference && !type_reference->target.empty()) {
                where.file = type_reference->target;
                where.bytes = type_reference->declaration;
                return location(*analysis, where);
            }
        }
    }
    return {};
}
} // namespace crux::lsp
