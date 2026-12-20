#include "sema/CheckerInternal.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Agni {

namespace {
void record_rule_failure(Checker& checker, Source& source, diagnostic_rules::Rule rule, Span span,
                         std::string message, std::string operation, std::string note,
                         std::string place = {},
                         std::initializer_list<diagnostic_rules::LocalOrigin> origins = {}) {
    auto diagnostic = diagnostic_rules::error(source, rule, span, std::move(message),
                                              std::move(operation), std::move(note));
    auto& facts = *diagnostic.m_Facts;
    facts.m_Place = std::move(place);
    for (const auto& item : origins) {
        if (item.span.m_Start < item.span.m_End && item.span.m_End <= source.m_Text.size()) {
            facts.m_Origin.push_back({item.role, source.Locate(item.span), item.message});
        }
    }
    checker.record_stop(source, std::move(diagnostic));
}
}  // namespace

// SA.6 slice 2 (D-C295): the stream kind fn `leaf` of `home` declares by
// `@runtime::print("kind")` (the choice's index), none when it carries no such annotation.
std::optional<uint64_t> Checker::print_stream(const Module& home, const std::string& leaf) {
    const auto* entry = annotations::Find("runtime", "print");
    for (const auto& f : home.functions) {
        if (f.name != leaf) {
            continue;
        }
        for (const auto& a : f.annotations) {
            if (a.space != "runtime" || a.name != "print" || !a.text || !entry) {
                continue;
            }
            const auto at = std::ranges::find(entry->choices, std::string_view(*a.text));
            if (at != entry->choices.end()) {
                return static_cast<uint64_t>(at - entry->choices.begin());
            }
        }
    }
    return std::nullopt;
}
// SA.6 slice 2 (D-C295): the one type of `home` conforming to `fmt::Handler` (its leaf
// name), empty when there is none or more than one.
std::string Checker::print_handler_type(const Module& home) const {
    const auto* marker = handler_marker();
    std::string found;
    size_t count = 0;
    const auto prefix = home.name + '.';
    for (const auto& [interface, key] : program.conformances) {
        if (interface != marker || !key.starts_with(prefix) ||
            key.find('.', prefix.size()) != std::string::npos) {
            continue;
        }
        found = key.substr(prefix.size());
        ++count;
    }
    return count == 1 ? found : std::string{};
}
bool Checker::print_statement(Stmt& st) {
    if ((st.kind != Stmt::Expression && st.kind != Stmt::Discard && st.kind != Stmt::Return &&
         st.kind != Stmt::Match) ||
        !st.expr) {
        return false;
    }
    E* slot = &st.expr;
    if (st.kind == Stmt::Match) {
        if (st.expr->kind != Expr::Match || st.expr->args.empty()) {
            return false;
        }
        slot = &st.expr->args[0];
    }
    if ((*slot)->kind == Expr::Try && (*slot)->args.size() == 1) {
        slot = &(*slot)->args[0];
    }
    Expr& call = **slot;
    if (call.kind != Expr::Call || call.args.size() != 1 || !text_operand(*call.args[0]) ||
        scopes.HasLocalRoot(call.text)) {
        return false;
    }
    // SA.6 slice 2 (D-C295): the callee declares the rewrite: `@runtime::print("kind")` on a
    // shipped-std fn; its module's `fmt::Handler` type is the hidden local.
    const auto member = FindModuleMember(program, unit, call.text);
    if (!member) {
        return false;
    }
    const auto stream = print_stream(*member->first, member->second);
    const auto handler = stream ? print_handler_type(*member->first) : std::string{};
    if (handler.empty()) {
        return false;
    }
    std::string home;
    for (size_t i = 0; i < program.units.size(); ++i) {
        if (&program.units[i]->module == member->first && program.units[i]->shipped_std) {
            home = "$print_home" + std::to_string(i);
            if (!unit.imports.contains(home)) {
                if (active_body_ctx && active_body_ctx->speculative) {
                    DeferNonInstanceTask();
                    return false;
                }
                unit.imports.try_emplace(home, i);
            }
        }
    }
    if (home.empty()) {
        return false;
    }
    const auto kind = *stream;
    const Span span = call.span;
    const auto name = "$print" + std::to_string(print_handlers++);
    auto init = make_expr();
    init->kind = Expr::Call;
    init->text = home + '.' + handler + ".to";
    init->module_segments = 1;
    init->span = span;
    init->args.push_back(handler_number(kind, span));
    auto binding = make_stmt();
    binding->kind = Stmt::Binding;
    binding->span = span;
    binding->name = name;
    binding->mutable_binding = true;
    binding->expr = std::move(init);
    auto write = make_expr();
    write->kind = Expr::Call;
    write->text = name + ".try_write";
    write->span = span;
    write->args.push_back(std::move(call.args[0]));
    *slot = std::move(write);
    Stmt block;
    block.kind = Stmt::Block;
    block.span = st.span;
    block.statements.push_back(std::move(binding));
    const bool is_inferred_return = inferred_return.site == &st;
    block.statements.push_back(make_stmt(std::move(st)));
    if (is_inferred_return) {
        inferred_return.site = block.statements.back().get();
    }
    st = std::move(block);
    return true;
}
// L1 slice 2: whether a struct type (an instance answers by its template) declares method
// `name`, without the lookup's diagnostics.
bool Checker::has_method(Type type, const std::string& name) {
    while (type.reference() || type.form == Type::Owner) {
        type = *type.element;
    }
    auto structure = program.structures->find(type.name);
    if (structure == program.structures->end()) {
        return false;
    }
    const auto* named =
        structure->second->instance_of ? structure->second->instance_of : structure->second;
    const auto qualified = named->name + '.' + name;
    for (const auto& target : program.units) {
        if (target->module.name != structure->second->module_name) {
            continue;
        }
        for (const auto& f : target->module.functions) {
            if (f.name == qualified) {
                return true;
            }
        }
    }
    const auto* methods = structure->second->interface_methods.get();
    return methods && methods->contains(name);
}
E Checker::method_call(E receiver, const std::string& method, Span span) const {
    auto call = make_expr();
    call->span = span;
    if (receiver->kind == Expr::Name) {
        call->kind = Expr::Call;
        call->text = receiver->text + "." + method;
    } else {
        call->kind = Expr::MethodCall;
        call->text = method;
        call->args.push_back(std::move(receiver));
    }
    return call;
}
// L1 slice 2 (D631, D-C265): the parser wrote `for (x in xs)` as the view index loop
// `{ [let $aN = v;] let $sN = &xs[..]; var $iN: usize = 0; for (; $iN < $sN.len(); $iN += 1)
// { let x = &$sN[$iN]; body } }`. `told` = the iterable's type. Arrays / views keep it. A
// container with `as_slice()` (`as_mut_slice()` for `&mut xs`) keeps the index loop over
// that view. Anything with `next()` (std::iter::Iterator), or with `iter()` / `iter_mut()`
// giving one, becomes `{ .. var $sN = it; for (; true;) { if let x = $sN.next() { body }
// else { break; } } }`, so labels / `continue` still target the loop.
// L1 slice 5 (D631, D-C268): `for (x in r)` over a std::ops::Range / RangeInclusive value
// counts a copy: `{ var $sN = r; for (; $sN.start < $sN.end; $sN.start += 1) { let x =
// $sN.start; body } }` (`<=` for RangeInclusive), the same counting loop as `a..b`.
void Checker::range_value_form(Stmt& st, size_t at, bool inclusive, bool borrowed) {
    auto& view = *st.statements[at];
    const Span head = view.span;
    const std::string counter = view.name;
    const auto range_field = [&](const char* name, Span span) {
        auto base = make_expr();
        base->kind = Expr::Name;
        base->text = counter;
        base->span = span;
        auto member = make_expr();
        member->kind = Expr::Member;
        member->text = name;
        member->span = span;
        member->args.push_back(std::move(base));
        return member;
    };
    view.mutable_binding = true;
    view.expr = std::move(view.expr->args[0]->args[0]);
    // `for (i in &r)` / a `&Range<T>` value: the counter is a copy of the range itself, so
    // `start` steps in the copy, never through the reference (E0104 otherwise).
    if (view.expr->kind == Expr::Borrow && view.expr->text == "&") {
        view.expr = std::move(view.expr->args[0]);
    } else if (borrowed) {
        auto dereference = make_expr();
        dereference->kind = Expr::Dereference;
        dereference->span = view.expr->span;
        dereference->args.push_back(std::move(view.expr));
        view.expr = std::move(dereference);
    }
    const std::string index_name = st.statements[at + 1]->name;
    if (!st.for_enumerate) {
        st.statements.erase(st.statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
    }
    auto& loop = *st.statements.back();
    auto compare = make_expr();
    compare->kind = Expr::Binary;
    compare->text = inclusive ? "<=" : "<";
    compare->span = head;
    compare->args.push_back(range_field("start", head));
    compare->args.push_back(range_field("end", head));
    loop.condition = std::move(compare);
    loop.increment->place = range_field("start", head);
    auto& element = *loop.body->statements[0];
    if (st.for_enumerate) {
        auto idx = make_expr();
        idx->kind = Expr::Name;
        idx->text = index_name;
        idx->span = element.span;
        auto pair = make_expr();
        pair->kind = Expr::Initializer;
        pair->text = "$tuple";
        pair->span = element.span;
        pair->field_names = {"0", "1"};
        pair->args.push_back(std::move(idx));
        pair->args.push_back(range_field("start", element.span));
        element.expr = std::move(pair);
        auto bump = make_stmt();
        bump->kind = Stmt::Assign;
        bump->op = "+=";
        bump->span = head;
        bump->place = make_expr();
        bump->place->kind = Expr::Name;
        bump->place->text = index_name;
        bump->place->span = head;
        bump->expr = make_expr();
        bump->expr->kind = Expr::Integer;
        bump->expr->text = "1";
        bump->expr->span = head;
        loop.body->statements.insert(loop.body->statements.begin() + 1, std::move(bump));
    } else {
        element.expr = range_field("start", element.span);
    }
    if (inclusive) {
        // HX1.4 (L627, L1636): a RangeInclusive value ending at the type max stops there.
        auto flag = InclusiveRangeStep(
            loop, [&](Span span) { return range_field("start", span); },
            [&](Span span) { return range_field("end", span); }, counter + "$g", head);
        st.statements.insert(st.statements.end() - 1, std::move(flag));
    }
}
void Checker::promote_loop_element_borrow_mut(Stmt& st) {
    if (st.statements.empty() || !st.statements.back() || !st.statements.back()->body) {
        return;
    }
    auto& loop_body = *st.statements.back()->body;
    if (!loop_body.statements.empty() && loop_body.statements[0] &&
        loop_body.statements[0]->expr) {
        Expr* elem = loop_body.statements[0]->expr.get();
        if (st.for_enumerate && elem->kind == Expr::Initializer && elem->args.size() == 2) {
            elem = elem->args[1].get();
        }
        if (elem && elem->kind == Expr::Borrow && elem->text == "&") {
            elem->text = "&mut";
        }
    }
}
void Checker::for_in_form(Stmt& st, size_t at, const std::optional<Type>& told) {
    st.for_in = false;
    if (!told) {
        return;
    }
    const bool told_mut = told->form == Type::MutableReference;
    Type base = *told;
    while (base.reference() || base.form == Type::Owner) {
        base = *base.element;
    }
    if (base.form == Type::Array) {
        if (!st.for_exclusive && told_mut && st.statements[at] && st.statements[at]->expr &&
            st.statements[at]->expr->kind == Expr::Borrow &&
            st.statements[at]->expr->text == "&") {
            st.for_exclusive = true;
            st.statements[at]->expr->text = "&mut";
            promote_loop_element_borrow_mut(st);
        }
        return;
    }
    if (base.form == Type::Parameter || !program.structures->contains(base.name)) {
        return; // views, arrays and anything else keep the index form (its errors)
    }
    const auto* range_type = program.structures->at(base.name);
    const bool inclusive = program.is_lang_item(LangItem::RangeInclusive, range_type);
    if (inclusive || program.is_lang_item(LangItem::Range, range_type)) {
        if (range_type->instance_args.size() != 1 || !range_type->instance_args[0].integer()) {
            fail_nonthrowing(
                s, "E0102",
                "a `for` over a range needs integer bounds, found " + display_type(*told),
                st.statements[at]->span);
            return;
        }
        range_value_form(st, at, inclusive, told->reference());
        return;
    }
    auto& view = *st.statements[at];
    auto& receiver = view.expr->args[0]->args[0];
    const Span head = view.span;
    const bool exclusive = st.for_exclusive || told_mut;
    if (exclusive && !st.for_exclusive) {
        st.for_exclusive = true;
        promote_loop_element_borrow_mut(st);
    }
    E iterator;
    E place; // `&mut w` over a ref-struct iterator: `w.next()` runs on the place itself
    if (has_method(base, "next")) {
        if (exclusive && base.ref_struct()) {
            // A reference to a ref struct cannot be bound (E0902), so no `$sN = &mut w`;
            // each step borrows `w` for its `next()` call only.
            place = std::move(receiver);
        } else {
            iterator = std::move(receiver);
            if (!exclusive && iterator->kind == Expr::Name &&
                iterator->text.starts_with("$a")) {
                // `for (v in make())`: the call result lives in the hidden `$aN`; the loop's
                // iterator takes it over (a noncopyable iterator would otherwise be E0205).
                auto moved = make_expr();
                moved->kind = Expr::Move;
                moved->text = "move";
                moved->span = iterator->span;
                moved->args.push_back(std::move(iterator));
                iterator = std::move(moved);
            }
            if (exclusive && !told_mut) {
                auto borrow = make_expr();
                borrow->kind = Expr::Borrow;
                borrow->text = "&mut";
                borrow->span = head;
                borrow->args.push_back(std::move(iterator));
                iterator = std::move(borrow);
            }
        }
    } else if (const char* slice = exclusive ? "as_mut_slice" : "as_slice";
               has_method(base, slice)) {
        view.expr = method_call(std::move(receiver), slice, head);
        return;
    } else if (const char* iter = exclusive ? "iter_mut" : "iter"; has_method(base, iter)) {
        iterator = method_call(std::move(receiver), iter, head);
    } else {
        fail_nonthrowing(s, "E0102",
                         "cannot iterate over " + display_type(*told) +
                             ": a `for` takes a range, an array, a view, a container with `" +
                             (exclusive ? "as_mut_slice" : "as_slice") +
                             "()` or a std::iter::Iterator (`next(self: &mut Self): Self.Item?`)",
                         head);
        return;
    }
    const std::string view_name = view.name;
    const std::string index_name = st.statements[at + 1]->name;
    const bool enumerating = st.for_enumerate;
    if (place) {
        // Drop the view (and index unless enumerating); the loop statement slides into `at`.
        const auto first = st.statements.begin() + static_cast<std::ptrdiff_t>(at);
        st.statements.erase(first, first + (enumerating ? 1 : 2));
    } else {
        view.mutable_binding = true;
        view.expr = std::move(iterator);
        if (!enumerating) {
            st.statements.erase(st.statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        }
    }
    auto& loop = *st.statements.back();
    auto truth = make_expr();
    truth->kind = Expr::Boolean;
    truth->text = "true";
    truth->span = head;
    loop.condition = std::move(truth);
    loop.increment = nullptr;
    auto& body = *loop.body;
    auto element = std::move(body.statements[0]);
    std::vector<S> tail_parts;
    for (size_t k = 1; k + 1 < body.statements.size(); ++k) {
        tail_parts.push_back(std::move(body.statements[k]));
    }
    auto user = std::move(body.statements.back());
    auto step = make_stmt();
    step->kind = Stmt::IfLet;
    const bool wrap_body = enumerating || element->destructure || !tail_parts.empty();
    const std::string iter_item = wrap_body ? (view_name + "$it") : element->name.Str();
    step->name = iter_item;
    step->span = {element->span.m_Start, user->span.m_End};
    auto name = make_expr();
    name->kind = Expr::Name;
    name->text = view_name;
    name->span = element->span;
    step->condition =
        method_call(place ? std::move(place) : std::move(name), "next", element->span);
    if (wrap_body) {
        auto wrapped = make_stmt();
        wrapped->kind = Stmt::Block;
        wrapped->span = user->span;
        auto item_name = make_expr();
        item_name->kind = Expr::Name;
        item_name->text = iter_item;
        item_name->span = element->span;
        auto moved_item = make_expr();
        moved_item->kind = Expr::Move;
        moved_item->text = "move";
        moved_item->span = element->span;
        moved_item->args.push_back(std::move(item_name));
        if (enumerating) {
            auto idx = make_expr();
            idx->kind = Expr::Name;
            idx->text = index_name;
            idx->span = element->span;
            auto pair = make_expr();
            pair->kind = Expr::Initializer;
            pair->text = "$tuple";
            pair->span = element->span;
            pair->field_names = {"0", "1"};
            pair->args.push_back(std::move(idx));
            pair->args.push_back(std::move(moved_item));
            element->expr = std::move(pair);
        } else {
            element->expr = std::move(moved_item);
        }
        wrapped->statements.push_back(std::move(element));
        for (auto& part : tail_parts) {
            wrapped->statements.push_back(std::move(part));
        }
        if (enumerating) {
            auto bump = make_stmt();
            bump->kind = Stmt::Assign;
            bump->op = "+=";
            bump->span = head;
            bump->place = make_expr();
            bump->place->kind = Expr::Name;
            bump->place->text = index_name;
            bump->place->span = head;
            bump->expr = make_expr();
            bump->expr->kind = Expr::Integer;
            bump->expr->text = "1";
            bump->expr->span = head;
            wrapped->statements.push_back(std::move(bump));
        }
        wrapped->statements.push_back(std::move(user));
        step->body = std::move(wrapped);
    } else {
        step->body = std::move(user);
    }
    auto brk = make_stmt();
    brk->kind = Stmt::Break;
    brk->span = head;
    auto stop = make_stmt();
    stop->kind = Stmt::Block;
    stop->span = head;
    stop->statements.push_back(std::move(brk));
    step->otherwise = std::move(stop);
    body.statements.clear();
    body.statements.push_back(std::move(step));
}
void Checker::reject_ignored_result(const Stmt& st,
                                        std::optional<size_t> try_group_end) {
    const bool match = st.kind == Stmt::Match;
    const auto span = st.span;
    auto diagnostic = diagnostic_rules::error(
        s, match ? diagnostic_rules::ignored_match : diagnostic_rules::ignored_result, span,
        match ? "the result of this match must be handled or explicitly discarded"
              : "a result must be handled, propagated, returned, or explicitly discarded",
        match ? "ignore-match" : "ignore",
        "Handle the failure locally, or review whether it should leave this function or be "
        "ignored.");
    const auto& type = st.expr->type;
    // Only written statements accept prefixes. Do not discard a Linear payload
    // or turn a synthetic match, yield or expression body into a statement.
    if (current_function && !current_function->expression_body && !st.if_let_pattern &&
        span.m_Start < span.m_End && span.m_End <= s.m_Text.size() &&
        (match || s.m_Text[span.m_End - 1] == ';')) {
        const auto hash =
            program.check_index ? program.check_index->EditHash(s) : sha256_hex(s.m_Text);
        const auto offer = [&](std::string title, std::string prefix,
                               std::optional<size_t> close = {}) {
            if (close) {
                if (*close <= span.m_Start || *close >= span.m_End) {
                    return;
                }
                prefix += '(';
            }
            auto& fix = diagnostic.m_Facts->m_Reviews.emplace_back(std::move(title), s.m_Path, hash);
            fix.m_Edits.push_back({{span.m_Start, span.m_Start}, prefix});
            if (close) {
                fix.m_Edits.push_back({{*close, *close}, ")"});
            } else if (match && s.m_Text[span.m_End - 1] != ';') {
                fix.m_Edits.push_back({{span.m_End, span.m_End}, ";"});
            }
        };
        // Consult the same direct wraps as try, without emitting a second
        // diagnostic for a hypothetical two-step propagation.
        if (result.form == Type::Result && result.error && type.form == Type::Result &&
            type.error && !type.element->contains_result() &&
            !type.element->contains_linear() &&
            (*result.error == *type.error ||
             direct_wrap(wrapping_enum(*result.error), *type.error) >= 0)) {
            offer("Propagate error with 'try'", "try ", try_group_end);
        }
        if (!type.contains_linear()) {
            offer("Discard the result", "discard ");
        }
    }
    record_stop(s, std::move(diagnostic));
    return;
}
bool Checker::statement(Stmt& st, bool own_scope) {
    if (print_statement(st)) {
        if (aborted()) {
            return false;
        }
        return statement(st, own_scope);
    }
    if (aborted()) {
        return false;
    }
    switch (st.kind) {
    case Stmt::Block: {
        struct ScopePop {
            decltype(scopes)& s;
            bool active;
            ~ScopePop() {
                if (active) {
                    s.Pop();
                }
            }
        };
        if (own_scope) {
            scopes.Push();
        }
        const ScopePop block_scope{scopes, own_scope};
        // Restored on every exit, a failed check (Stop) included (R2.5 debt row).
        const DepthRestore depth(unsafe_depth, unsafe_depth + (st.unsafe_block ? 1 : 0));
        // H7.4 slice 2: an early-exit guard (`if (!arch::has_feature("x")) { return ..; }`)
        // enables x for the rest of this block; dropped at its end, a failed check included.
        struct GuardRestore {
            std::vector<std::vector<std::string>>& guards;
            size_t size;
            ~GuardRestore() {
                while (guards.size() > size) {
                    guards.pop_back();
                }
            }
        } guard_restore{feature_guards, feature_guards.size()};
        bool returned = false;
        if (st.range_for && st.statements.size() >= 3 &&
            st.statements[0]->kind == Stmt::Binding &&
            st.statements[1]->kind == Stmt::Binding && !st.statements[0]->annotation &&
            !st.statements[1]->annotation && st.statements.back()->kind == Stmt::For &&
            st.statements.back()->body && st.statements.back()->body->statements.size() >= 2 &&
            st.statements.back()->body->statements[0]->kind == Stmt::Binding) {
            auto is_nonneg_untyped_lit = [](const Expr* ex) {
                return ex && ex->kind == Expr::Integer &&
                       ex->literal == Expr::Literal::Number && !ex->constant;
            };
            if (is_nonneg_untyped_lit(st.statements[0]->expr.get()) &&
                is_nonneg_untyped_lit(st.statements[1]->expr.get())) {
                const std::string& loop_var = st.statements.back()->body->statements[0]->name;
                const auto expr_has_var = [&](auto& self, const Expr* ex) -> bool {
                    if (!ex || ex->kind == Expr::Cast) {
                        return false;
                    }
                    if (ex->kind == Expr::Name && ex->text == loop_var) {
                        return true;
                    }
                    if (ex->kind == Expr::Unary &&
                        (ex->text == "-" || ex->text == "+" || ex->text == "~")) {
                        return !ex->args.empty() && self(self, ex->args[0].get());
                    }
                    if (ex->kind == Expr::Binary &&
                        (ex->text == "+" || ex->text == "-" || ex->text == "*" ||
                         ex->text == "/" || ex->text == "%" || ex->text == "&" ||
                         ex->text == "|" || ex->text == "^" || ex->text == "<<" ||
                         ex->text == ">>")) {
                        return ex->args.size() >= 2 &&
                               (self(self, ex->args[0].get()) || self(self, ex->args[1].get()));
                    }
                    return false;
                };
                // This scan precedes checking the body. A receiver that depends on a
                // body binding cannot be resolved or cached in the enclosing scope.
                std::vector<std::string_view> locals;
                const auto uses_local = [&](auto& self, const Expr* e) -> bool {
                    if (!e) {
                        return false;
                    }
                    if (e->kind == Expr::Name || e->kind == Expr::Call) {
                        const auto root =
                            std::string_view(e->text).substr(0, e->text.find('.'));
                        if (root == loop_var ||
                            std::ranges::find(locals, root) != locals.end()) {
                            return true;
                        }
                    }
                    return std::ranges::any_of(
                        e->args, [&](const auto& arg) { return self(self, arg.get()); });
                };
                std::function<bool(const Expr*)> expr_uses_idx;
                std::function<bool(const Stmt*)> stmt_uses_idx;
                expr_uses_idx = [&](const Expr* ex) -> bool {
                    if (!ex || aborted()) {
                        return false;
                    }
                    if (ex->kind == Expr::Index && ex->args.size() >= 2 &&
                        std::any_of(ex->args.begin() + 1, ex->args.end(), [&](const auto& arg) {
                            return expr_has_var(expr_has_var, arg.get());
                        })) {
                        if (uses_local(uses_local, ex->args[0].get())) {
                            return true;
                        }
                        bool idx_type_usize = true;
                        const auto base_hint = hint(ex->args[0]);
                        if (aborted()) {
                            return false;
                        }
                        if (base_hint) {
                            Type base = *base_hint;
                            while (base.reference() || base.form == Type::Owner) {
                                base = *base.element;
                            }
                            if (user_operand(base) && !DistinctStructure(program, base)) {
                                idx_type_usize = false;
                                if (const Interface* iface =
                                        program.lang_interface(LangItem::Index)) {
                                    const auto key = ConformanceKey(program, base);
                                    for (auto it = program.conformance_methods.lower_bound(
                                             {iface, key, "", ""});
                                         it != program.conformance_methods.end() &&
                                         std::get<0>(it->first) == iface &&
                                         std::get<1>(it->first) == key;
                                         ++it) {
                                        if (std::get<3>(it->first) == "index" &&
                                            it->second.first &&
                                            it->second.first->parameters.size() >= 2 &&
                                            it->second.first->parameters[1].type ==
                                                Type{"usize"}) {
                                            idx_type_usize = true;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                        if (idx_type_usize) {
                            return true;
                        }
                    }
                    for (const auto& a : ex->args) {
                        if (expr_uses_idx(a.get())) {
                            return true;
                        }
                    }
                    for (const auto& arm : ex->arms) {
                        if (!arm) {
                            continue;
                        }
                        if (std::ranges::find(arm->bindings, loop_var) != arm->bindings.end()) {
                            continue;
                        }
                        const auto mark = locals.size();
                        locals.insert(locals.end(), arm->bindings.begin(), arm->bindings.end());
                        if (expr_uses_idx(arm->guard.get()) || expr_uses_idx(arm->expr.get()) ||
                            stmt_uses_idx(arm->body.get())) {
                            return true;
                        }
                        locals.resize(mark);
                    }
                    return false;
                };
                stmt_uses_idx = [&](const Stmt* snode) -> bool {
                    if (!snode || aborted()) {
                        return false;
                    }
                    if (snode->kind == Stmt::Block) {
                        const auto mark = locals.size();
                        for (const auto& sub : snode->statements) {
                            if (!sub) {
                                continue;
                            }
                            if (sub->kind == Stmt::Binding) {
                                if (expr_uses_idx(sub->expr.get())) {
                                    return true;
                                }
                                if (sub->name == loop_var) {
                                    break;
                                }
                                locals.push_back(sub->name);
                                continue;
                            }
                            if (stmt_uses_idx(sub.get())) {
                                return true;
                            }
                        }
                        locals.resize(mark);
                        return false;
                    }
                    if (expr_uses_idx(snode->expr.get()) ||
                        expr_uses_idx(snode->condition.get()) ||
                        expr_uses_idx(snode->place.get())) {
                        return true;
                    }
                    if (snode->kind == Stmt::IfLet) {
                        if (snode->name != loop_var) {
                            locals.push_back(snode->name);
                            if (stmt_uses_idx(snode->body.get())) {
                                return true;
                            }
                            locals.pop_back();
                        }
                        return stmt_uses_idx(snode->otherwise.get());
                    }
                    return stmt_uses_idx(snode->init.get()) ||
                           stmt_uses_idx(snode->body.get()) ||
                           stmt_uses_idx(snode->otherwise.get()) ||
                           stmt_uses_idx(snode->increment.get());
                };
                const bool uses_idx =
                    stmt_uses_idx(st.statements.back()->body->statements[1].get());
                if (aborted()) {
                    return false;
                }
                if (uses_idx) {
                    st.statements[0]->annotation = Type{"usize"};
                    st.statements[1]->annotation = Type{"usize"};
                }
            }
        }
        for (size_t i = 0; i < st.statements.size(); ++i) {
            if (st.for_in && i == 0 && !st.statements[0]->name.StartsWith("$a")) {
                const auto iter_hint = hint(st.statements[0]->expr->args[0]->args[0]);
                if (aborted()) {
                    return false;
                }
                for_in_form(st, 0, iter_hint);
                if (aborted()) {
                    return false;
                }
            } else if (st.for_in && i == 1) {
                for_in_form(st, 1, st.statements[0]->type);
                if (aborted()) {
                    return false;
                }
            }
            auto& child = st.statements[i];
            exit_guard.clear();
            const size_t form_mark = statement_forms.size();
            bool r = statement(*child);
            if (aborted()) {
                return false;
            }
            returned = returned || r;
            if (child->destructure && child->destructure->allow_ref &&
                child->type.reference()) {
                const std::string ref_op =
                    child->type.form == Type::MutableReference ? "&mut" : "&";
                int nest_depth = 1;
                for (size_t j = i + 1; j < st.statements.size() && nest_depth > 0; ++j) {
                    auto& part = *st.statements[j];
                    if (part.destructure) {
                        ++nest_depth;
                    }
                    if (part.destructure_end) {
                        --nest_depth;
                        continue;
                    }
                    if (part.kind == Stmt::Binding && part.expr &&
                        part.expr->kind == Expr::Move && !part.expr->args.empty() &&
                        part.expr->args[0]->kind == Expr::Member &&
                        part.expr->args[0]->args[0]->kind == Expr::Name &&
                        part.expr->args[0]->args[0]->text == child->name) {
                        auto borrow = make_expr();
                        borrow->kind = Expr::Borrow;
                        borrow->text = ref_op;
                        borrow->span = part.expr->span;
                        borrow->args.push_back(std::move(part.expr->args[0]));
                        part.expr = std::move(borrow);
                    }
                }
            }
            if (child->kind == Stmt::If && !exit_guard.empty()) {
                feature_guards.push_back(std::move(exit_guard));
                exit_guard.clear();
            }
            if (st.range_for && i == 0 && st.statements[1]->kind == Stmt::Binding) {
                // L1 (D-C264): a range `for` counts in one integer type; the second bound
                // takes the first one's (the parser puts a literal bound second).
                if (!child->type.integer()) {
                    fail_nonthrowing(s, "E0102",
                                     "a range `for` needs integer bounds, found " +
                                         display_type(child->type),
                                     child->span);
                    return false;
                }
                if (!st.statements[1]->annotation) {
                    st.statements[1]->annotation = child->type;
                }
            }
            if (statement_forms.size() > form_mark) {
                i = if_statement_form(st, i, form_mark);
                if (aborted()) {
                    return false;
                }
            }
        }
        return returned;
    }
    case Stmt::Binding:
        if (st.async_let) {
            if (!current_function || !current_function->async_function) {
                fail_nonthrowing(s, "E0920", "`async let` is allowed only in an `async fn`",
                                 st.span);
                return false;
            }
            if (defer_depth > 0) {
                fail_nonthrowing(s, "E0901", "`async let` is not allowed inside `defer`",
                                 st.span);
                return false;
            }
        }
        if (st.annotation) {
            st.annotation = ResolveLocalType(program, unit, scopes, *st.annotation, st.span);
            if (aborted()) {
                return false;
            }
        }
        if (!st.expr) {
            // D1121: a `let` set by the statement form of its `if` initializer (an
            // instance recheck sees it again).
            st.type = *st.annotation;
            st.symbol = symbols_.Bind(st.name, st.type, true, st.span);
            break;
        }
        expression(st.expr, st.async_let ? std::nullopt : st.annotation);
        if (aborted()) {
            return false;
        }
        st.type = st.expr->type;
        if (st.destructure) {
            CheckDestructure(program, unit, s, scopes, st);
            if (aborted()) {
                return false;
            }
        }
        // DF.3b slice 7 (D769): a local may hold a reference to a borrow-carrying value
        // (`let rr = &r`); each use of rr reads r's loans (borrow_cfg referents). Nested
        // forms (`(&R)?`, `&R[2]`, `& &R`) stay E0902 (D745: two-level loans at the top).
        if (ReferencesBorrowing(st.type) && !(st.type.reference() && st.type.element &&
                                               !ReferencesBorrowing(*st.type.element))) {
            record_rule_failure(
                *this, s, diagnostic_rules::nested_binding, st.span,
                "a reference to a ref struct can only be held at the top level", "bind",
                "The checker cannot track the inner loans of a nested reference. Keep "
                "the reference in a top-level local (for example, `let r = &v;`) and "
                "use that binding directly.",
                st.name,
                {{"expression", st.expr->span,
                  "this initializer nests a reference to a value carrying borrows"}});
            return false;
        }
        if (st.async_let) {
            Type out_type;
            InternedString out_link;
            std::shared_ptr<const InstanceCall> out_call;
            resolve_operation(st.type, st.span, st.expr->span, "async let", out_type, out_link,
                              out_call);
            if (aborted()) {
                return false;
            }
            if (out_type.contains_linear() || HoldsLinearParameter(program, out_type)) {
                FailUnconsumed(program, s,
                    out_type,
                    "`async let` cannot bind an operation whose output is linear; `await` it "
                    "directly",
                    st.expr->span, st.expr.get(), "async let");
                return false;
            }
            if (st.annotation && out_type != *st.annotation) {
                fail_nonthrowing(s, "E0102",
                                 "expected " + display_type(*st.annotation) + ", found " +
                                     display_type(out_type),
                                 st.expr->span);
                return false;
            }
            st.symbol = symbols_.Bind(st.name, st.type, st.mutable_binding, st.span);
            async_let_polls[st.symbol] = out_link;
            st.condition = make_async_let_condition(std::move(out_type), out_link,
                                                    std::move(out_call), st.span);
            if (aborted()) {
                return false;
            }
            break;
        }
        st.symbol = symbols_.Bind(st.name, st.type, st.mutable_binding, st.span);
        break;
    case Stmt::Expression: {
        // A prefix binds more tightly than a binary operator or cast. Save
        // the written operand limit before checking can lower an operator
        // to a call. The closing parenthesis precedes trailing comments.
        std::optional<size_t> try_group_end;
        if (!st.expr->parenthesized &&
            (st.expr->kind == Expr::Binary || st.expr->kind == Expr::Cast)) {
            try_group_end = st.expr->span.m_End;
        }
        assert_statement = st.expr.get();
        expression(st.expr);
        assert_statement = nullptr;
        if (aborted()) {
            return false;
        }
        if (inferred_return.site == &st && st.expr->type.name != "void") {
            if (inferred_return.void_return) {
                fail_nonthrowing(s, "E0102",
                                 "return requires a " + display_type(st.expr->type) + " value",
                                 *inferred_return.void_return);
                return false;
            }
            if (st.expr->type.contains_borrow()) {
                record_rule_failure(
                    *this, s, diagnostic_rules::borrow_closure_result, st.span,
                    "a closure returning a borrow needs an explicit result type "
                    "and a source for the returned borrow",
                    "return",
                    "Declare a borrowed result type and its input source, or return an owned "
                    "value.",
                    {},
                    {{"loan", st.expr->span, "this expression produces the borrowed result"}});
                return false;
            }
            current_function->result = st.expr->type;
            move_return_value(st.expr);
            if (aborted()) {
                return false;
            }
            st.kind = Stmt::Return;
            return true;
        }
        if (st.expr->type.contains_result()) {
            reject_ignored_result(st, try_group_end);
            return false;
        } else if (st.expr->type.contains_linear()) {
            FailUnconsumed(program, s, st.expr->type, "a linear value is never consumed", st.span,
                            st.expr.get(), "ignore");
            return false;
        }
        // H2.1d: a statement call to a `never` fn ends the path, like `while (true)`.
        return st.expr->kind == Expr::Call && st.expr->terminates;
    }
    case Stmt::Discard:
        expression(st.expr);
        if (aborted()) {
            return false;
        }
        if (st.consume_self) {
            if (current_function && current_function->async_function) {
                fail_nonthrowing(s, "E0901",
                                 "'consume self;' is not supported inside an async function",
                                 st.span);
                return false;
            }
            if (!current_function || !current_function->receiver ||
                st.expr->kind != Expr::Name || st.expr->text != "self") {
                fail_nonthrowing(s, "E0102",
                                 "'consume self;' requires a by-value 'self' receiver", st.span);
                return false;
            }
            const Type& self_type = st.expr->type;
            if (self_type.reference() || self_type.form != Type::Named ||
                self_type.form == Type::Owner) {
                fail_nonthrowing(s, "E0102",
                                 "'consume self;' requires an owned by-value 'self' receiver",
                                 st.span);
                return false;
            }
            const auto found = program.structures->find(self_type.name.str());
            if (found == program.structures->end() || found->second->tuple) {
                fail_nonthrowing(s, "E0102", "'consume self;' requires a struct receiver",
                                 st.span);
                return false;
            }
            const Structure& structure = *found->second;
            if (structure.module_name != module.name) {
                if (structure.linear || (self_type.traits && self_type.traits->linear_root)) {
                    FailForeignDestructure(program, s,
                        self_type,
                        "'consume self;' is only allowed in the type's defining module",
                        st.span);
                    return false;
                }
                fail_nonthrowing(s, "E0206",
                                 "'consume self;' on '" + structure.name +
                                     "' would skip its destructor; only its defining module may",
                                 st.span);
                return false;
            }
            break;
        }
        // R4-4: a destructuring `let` end marker ends its value (fields moved out).
        if (!st.destructure_end && st.expr->type.contains_linear()) {
            // DF.4a (spec 9 Linear): only a move ends a linear value.
            FailUnconsumed(program, s, st.expr->type, "`discard` cannot end a linear value", st.span,
                            st.expr.get(), "discard");
            return false;
        }
        break;
    case Stmt::Match:
        check_match(*st.expr, {}, true);
        if (aborted()) {
            return false;
        }
        if (st.expr->type.contains_result()) {
            reject_ignored_result(st);
            return false;
        } else if (st.expr->type.contains_linear()) {
            FailUnconsumed(program, s, st.expr->type, "the linear value of this match is never consumed",
                            st.span, st.expr.get(), "ignore-match");
            return false;
        }
        return st.expr->terminates;
    case Stmt::Defer: {
        if (!st.body) {
            return false;
        }
        struct DeferRestore {
            size_t& depth;
            size_t saved_depth;
            size_t& loop_floor;
            size_t saved_floor;
            ~DeferRestore() {
                depth = saved_depth;
                loop_floor = saved_floor;
            }
        } defer_restore{defer_depth, defer_depth, defer_loop_floor, defer_loop_floor};
        defer_depth = defer_restore.saved_depth + 1;
        defer_loop_floor = loop_breaks.size();
        const size_t form_mark = statement_forms.size();
        statement(*st.body);
        if (aborted()) {
            return false;
        }
        if (statement_forms.size() > form_mark) {
            if (st.body->kind != Stmt::Block) {
                auto wrapper = make_stmt();
                wrapper->kind = Stmt::Block;
                wrapper->span = st.body->span;
                wrapper->statements.push_back(std::move(st.body));
                st.body = std::move(wrapper);
            }
            if_statement_form(*st.body, 0, form_mark);
            if (aborted()) {
                return false;
            }
        }
        break;
    }
    case Stmt::Assign: {
        {
            PlaceMark target{place_operands, st.place.get()};
            expression(st.place);
        }
        if (aborted()) {
            return false;
        }
        if (!st.place->is_place) {
            fail_nonthrowing(s, "E0106", "assignment requires an addressable place",
                             st.place->span);
            return false;
        }
        // c7 slice 4: `a[i] = v` / `a[i] op= v` write through `a.index_mut(i)`.
        if (!st.place->mutable_place) {
            const bool is_mut_index = mutable_index(*st.place);
            if (aborted()) {
                return false;
            }
            if (!is_mut_index) {
                const Expr* root = st.place.get();
                while ((root->kind == Expr::Member || root->kind == Expr::Index) &&
                       !root->args[0]->type.reference()) {
                    root = root->args[0].get();
                }
                if (root->kind == Expr::Dereference &&
                    root->args[0]->type.form == Type::ConstPointer) {
                    fail_nonthrowing(s, "E0104", "cannot write through a `const T*`; use a `T*`",
                                     st.place->span);
                    return false;
                }
                if (foreign_root(*st.place) >= 0) {
                    fail_nonthrowing(
                        s, "E0602",
                        "cannot assign to read-only C storage (`extern C let`); declare it "
                        "`extern C var`",
                        st.place->span);
                    return false;
                }
                if (root->kind == Expr::Name && root->link_name.StartsWith("crux_static_")) {
                    // H4.3 (spec 4): no `static mut`; T's own API mutates it.
                    fail_nonthrowing(
                        s, "E0862",
                        "a static is never assigned; mutate it through its type's API "
                        "(`Atomic`, `Mutex`, ..)",
                        st.place->span);
                    return false;
                }
                fail_nonthrowing(s, "E0104", "cannot assign through an immutable place",
                                 st.place->span);
                return false;
            }
        }
        st.type = st.place->type;
        // DF.2 (D128): a borrow stored through a reference to a ref struct may carry only
        // the loans the referent already holds there; src/borrow checks it (E0204).
        st.value_first = through_index_mut(st.place.get());
        if (st.op != "=") {
            auto bin = make_expr();
            bin->kind = Expr::Binary;
            bin->text = st.op.Substr(0, st.op.Size() - 1);
            bin->span = st.span;
            auto name = make_expr();
            name->kind = Expr::PlaceValue;
            name->type = st.type;
            name->span = st.span;
            bin->args.push_back(std::move(name));
            bin->args.push_back(std::move(st.expr));
            st.expr = std::move(bin);
        }
        expression(st.expr, st.type);
        if (aborted()) {
            return false;
        }
        // `f |= x` on a c enum: distinct_compare wrapped the Binary back into the enum type
        // (checked above). The compound statement (borrowing, lowering) reads args[1] of a
        // Binary and the old value from the place, so it keeps the repr-typed Binary: the
        // same IR integer as the enum.
        if (st.op != "=" && st.expr->kind == Expr::PointerMethod &&
            st.expr->text == "distinct_repr" && st.expr->args[0]->kind == Expr::Binary) {
            st.expr = std::move(st.expr->args[0]);
        }
        if (st.value_first && st.op != "=" && st.expr->kind == Expr::Call) {
            st.expr->operands_first = true; // `a[i] op= v` on a user type: v before the place
        }
        bit_constant(st.place->bit_width, st.type, *st.expr);
        if (aborted()) {
            return false;
        }
        break;
    }
    case Stmt::Return:
        if (defer_depth > 0) {
            fail_nonthrowing(s, "E0106", "`return` cannot leave a `defer`", st.span);
            return false;
        }
        if (current_function && current_function->never_result) {
            fail_nonthrowing(s, "E0815", "a `never` function cannot return", st.span);
            return false;
        }
        if (inferred_return.site && !inferred_return.void_return) {
            inferred_return.void_return = st.span;
        }
        if (wrap_return(st)) {
            if (aborted()) {
                return false;
            }
            return statement(st);
        }
        if (aborted()) {
            return false;
        }
        if (st.expr) {
            site_expression(st.expr, result);
            if (aborted()) {
                return false;
            }
            move_return_value(st.expr);
            if (aborted()) {
                return false;
            }
        } else if (result.name != "void") {
            fail_nonthrowing(s, "E0102", "return requires a " + result.name + " value", st.span);
            return false;
        }
        return true;
    case Stmt::If: {
        expression(st.condition, Type{"bool"});
        if (aborted()) {
            return false;
        }
        // H7.4: `if (arch::has_feature("x") && ..)` enables x in its then-block only.
        std::vector<std::string> guard;
        feature_guard_names(*st.condition, guard);
        const bool guarded = !guard.empty();
        if (guarded) {
            feature_guards.push_back(std::move(guard));
        }
        struct FeatureGuard {
            std::vector<std::vector<std::string>>& guards;
            bool active;
            ~FeatureGuard() {
                if (active) {
                    guards.pop_back();
                }
            }
        } fg{feature_guards, guarded};
        bool a = statement(*st.body);
        if (aborted()) {
            return false;
        }
        if (guarded) {
            feature_guards.pop_back();
            fg.active = false;
        }
        bool b = st.otherwise ? statement(*st.otherwise) : false;
        if (aborted()) {
            return false;
        }
        // H7.4 slice 2: the then-block never falls through, so the rest of the enclosing
        // block runs only with the condition false (read by Stmt::Block).
        exit_guard.clear();
        if (a && !st.otherwise) {
            feature_exit_names(*st.condition, exit_guard);
        }
        return a && b;
    }
    case Stmt::IfLet: {
        expression(st.condition);
        if (aborted()) {
            return false;
        }
        const auto& scrutinee = st.condition->type;
        // Spec l.263: a borrowed scrutinee (`&opt`, `&mut opt`, or any `&T?` / `&mut T?`
        // value) binds the payload as `&T` / `&mut T`; a value scrutinee binds it by value.
        const bool borrowed =
            scrutinee.reference() && scrutinee.element->form == Type::Optional;
        if (scrutinee.form != Type::Optional && !borrowed) {
            fail_nonthrowing(s, "E0102", "if let requires an optional scrutinee",
                             st.condition->span);
            return false;
        }
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            bool active = true;
            ~ScopePop() {
                if (active) {
                    s.Pop();
                }
            }
        } iflet_scope{scopes};
        st.type = borrowed ? Type::compose(scrutinee.form, *scrutinee.element->element)
                           : *scrutinee.element;
        ChargeValueResults(program, s, st.type, st.span);
        if (aborted()) {
            return false;
        }
        st.symbol = symbols_.Bind(st.name, st.type, false, st.span);
        bool a = statement(*st.body, false);
        if (aborted()) {
            return false;
        }
        scopes.Pop();
        iflet_scope.active = false;
        bool b = st.otherwise ? statement(*st.otherwise) : false;
        if (aborted()) {
            return false;
        }
        return a && b;
    }
    case Stmt::While:
    case Stmt::For: {
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } loop_scope{scopes};
        if (st.init) {
            statement(*st.init);
            if (aborted()) {
                return false;
            }
        }
        if (st.condition) {
            expression(st.condition, Type{"bool"});
            if (aborted()) {
                return false;
            }
        }
        if (!st.label.Empty()) {
            for (const auto& frame : loop_breaks) {
                if (frame.label == st.label) {
                    fail_nonthrowing(
                        s, "E0911",
                        "label '" + st.label + "' shadows the label of an enclosing loop",
                        st.span);
                    return false;
                }
            }
        }
        loop_breaks.push_back({false, false, st.label});
        struct LoopPop {
            decltype(loop_breaks)& breaks;
            bool active = true;
            ~LoopPop() {
                if (active) {
                    breaks.pop_back();
                }
            }
        } loop_pop{loop_breaks};
        statement(*st.body);
        if (aborted()) {
            return false;
        }
        if (st.increment) {
            statement(*st.increment);
            if (aborted()) {
                return false;
            }
        }
        const bool broke = loop_breaks.back().broke;
        const bool used = loop_breaks.back().label_used;
        loop_breaks.pop_back();
        loop_pop.active = false;
        if (!st.label.Empty() && !used) {
            fail_nonthrowing(s, "E0912",
                             "label '" + st.label +
                                 "' is never used; remove it or name it in a 'break' / 'continue'",
                             st.span);
            return false;
        }
        // Only a literal `while (true)` (parentheses allowed) without a break targeting it
        // never completes normally; other constant conditions are not inferred.
        return st.kind == Stmt::While && st.condition && st.condition->kind == Expr::Boolean &&
               st.condition->text == "true" && !broke;
    }
    case Stmt::ConstFor: {
        if (auto* ctx = active_body_ctx) {
            ctx->has_const_for = true;
        } else {
            program.has_const_for = true;
        }
        if (!st.const_for) {
            return false;
        }
        if (active_body_ctx && active_body_ctx->speculative) {
            st.const_for = std::make_shared<Stmt::ConstForInfo>(*st.const_for);
        }
        std::optional<Binding> found_var;
        bool is_variant_fields = false;
        int match_fn_arity = -1;
        if (st.expr) {
            std::string recv_name;
            Span recv_span = st.expr->span;
            std::string mname;
            if (st.expr->kind == Expr::MethodCall && st.expr->args.size() == 1 &&
                st.expr->args[0]->kind == Expr::Name) {
                recv_name = st.expr->args[0]->text;
                recv_span = st.expr->args[0]->span;
                mname = st.expr->text;
            } else if (st.expr->kind == Expr::Call && st.expr->args.empty()) {
                const auto dot = st.expr->text.rfind('.');
                if (dot != std::string::npos && scopes.HasLocalRoot(st.expr->text)) {
                    recv_name = st.expr->text.substr(0, dot);
                    mname = st.expr->text.substr(dot + 1);
                }
            }
            if (!mname.empty() && mname == "fields" && !st.expr->type_args) {
                is_variant_fields = true;
            } else if (!mname.empty() &&
                       (mname == "match_fn0" || mname == "match_fn1" || mname == "match_fn2")) {
                match_fn_arity = mname == "match_fn0" ? 0 : (mname == "match_fn1" ? 1 : 2);
            }
            if (is_variant_fields || match_fn_arity >= 0) {
                for (auto i = scopes.ReverseBegin(); i != scopes.ReverseEnd(); ++i) {
                    if (const auto it = i->find(recv_name); it != i->end()) {
                        found_var = it->second;
                        break;
                    }
                }
                const ConstForHandle want_handle =
                    is_variant_fields ? ConstForHandle::Variant : ConstForHandle::Method;
                if (!found_var || !const_for_symbols.contains(found_var->id) ||
                    const_for_symbols.at(found_var->id) != want_handle) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` iterable must be `meta::fields<T>()`, "
                        "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                        "`m.match_fn*()`",
                        st.expr->span);
                    return false;
                }
                if (st.expr->kind == Expr::Call) {
                    auto obj = make_expr();
                    obj->kind = Expr::Name;
                    obj->text = recv_name;
                    obj->span = recv_span;
                    st.expr->text = mname;
                    st.expr->kind = Expr::MethodCall;
                    st.expr->args.push_back(std::move(obj));
                }
                st.expr->args[0]->symbol = found_var->id;
                st.expr->args[0]->type = found_var->type;
            }
        }
        if (match_fn_arity >= 0) {
            if (const auto* code =
                    BuiltinArgumentError(*st.expr, static_cast<size_t>(match_fn_arity))) {
                fail_nonthrowing(
                    s, code,
                    "meta::Method.match_fn" + std::to_string(match_fn_arity) + " takes " +
                        std::to_string(match_fn_arity) + " type argument" +
                        (match_fn_arity == 1 ? "" : "s"),
                    st.expr->span);
                return false;
            }
            if (st.const_for->bounds.empty()) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` over `m.match_fn*()` requires at least a return type "
                    "parameter `<R>`",
                    st.span);
                return false;
            }
            std::vector<Type> resolved_prefixes;
            resolved_prefixes.reserve(static_cast<size_t>(match_fn_arity));
            if (st.expr->type_args) {
                for (const auto& ta : *st.expr->type_args) {
                    resolved_prefixes.push_back(ResolveLocalType(program, unit, scopes, ta.type, ta.span));
                    if (aborted()) {
                        return false;
                    }
                }
            }
            for (auto& p : st.const_for->bounds) {
                p.type = ScopedParameter(unit, st.span, p.name);
            }
            ResolveBounds(program, unit, st.const_for->bounds, BoundSite::kLocal);
            if (aborted()) {
                return false;
            }
            std::vector<GenericParam> loop_params;
            if (const auto* active_params = ActiveTypeParameters(program)) {
                loop_params = *active_params;
            }
            for (const auto& p : st.const_for->bounds) {
                loop_params.push_back(p);
            }
            struct ParamScope {
                Program& program;
                const std::vector<GenericParam>* prev;
                ~ParamScope() {
                    SetActiveTypeParameters(program, prev);
                }
            } param_scope{program, ActiveTypeParameters(program)};
            SetActiveTypeParameters(program, &loop_params);
            std::vector<Type> fn_params = resolved_prefixes;
            for (size_t i = 0; i + 1 < st.const_for->bounds.size(); ++i) {
                fn_params.push_back(st.const_for->bounds[i].type);
            }
            const Type fn_ret = st.const_for->bounds.back().type;
            const Type fn_type = Type::function_pointer(std::move(fn_params), fn_ret);
            st.const_for->kind = Stmt::ConstForInfo::Kind::MethodSig;
            st.const_for->parent_variant_symbol = found_var->id;
            st.const_for->target_type = const_for_method_targets.at(found_var->id);
            st.const_for->prefix_types = std::move(resolved_prefixes);
            st.const_for->field_type = fn_type;
            st.expr->type = Type{"void"};
            if (!st.label.Empty()) {
                for (const auto& frame : loop_breaks) {
                    if (frame.label == st.label) {
                        fail_nonthrowing(
                            s, "E0911",
                            "label '" + st.label +
                                "' shadows the label of an enclosing loop",
                            st.span);
                        return false;
                    }
                }
            }
            scopes.Push();
            st.name = st.const_for->var_name;
            st.type = fn_type;
            st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
            struct MultiParamCleanup {
                std::vector<const GenericParam*>& cf_params;
                size_t count = 0;
                ~MultiParamCleanup() {
                    while (count-- > 0) {
                        cf_params.pop_back();
                    }
                }
            } mp_cleanup{const_for_params, st.const_for->bounds.size()};
            for (const auto& bp : st.const_for->bounds) {
                const_for_params.push_back(&bp);
            }
            struct LoopScopeGuard {
                decltype(scopes)& scopes_;
                decltype(loop_breaks)& breaks_;
                bool active = true;
                ~LoopScopeGuard() {
                    if (active) {
                        breaks_.pop_back();
                        scopes_.Pop();
                    }
                }
            } loop_scope_guard{scopes, loop_breaks};
            loop_breaks.push_back({false, false, st.label});
            statement(*st.body);
            if (aborted()) {
                return false;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            loop_scope_guard.active = false;
            if (!st.label.Empty() && !used) {
                fail_nonthrowing(
                    s, "E0912",
                    "label '" + st.label +
                        "' is never used; remove it or name it in a 'break' / 'continue'",
                    st.span);
                scopes.Pop();
                return false;
            }
            scopes.Pop();
            return false;
        }
        bool is_variants = false;
        bool is_methods = false;
        int parent_variant_symbol = -1;
        Type target;
        if (is_variant_fields) {
            if (st.const_for->bounds.size() > 1) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` takes at most one field-type parameter `<F: Bounds>`",
                    st.const_for->bounds[1].span);
                return false;
            }
            parent_variant_symbol = found_var->id;
            target = const_for_variant_enums.at(parent_variant_symbol);
            st.const_for->kind = Stmt::ConstForInfo::Kind::VariantFields;
            st.const_for->parent_variant_symbol = parent_variant_symbol;
        } else {
            if (!st.expr || st.expr->kind != Expr::Call || !st.expr->args.empty() ||
                scopes.HasLocalRoot(st.expr->text)) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` iterable must be `meta::fields<T>()`, "
                    "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                    "`m.match_fn*()`",
                    st.expr ? st.expr->span : st.span);
                return false;
            }
            const auto selected = FindModuleMember(program, unit, st.expr->text);
            if (!selected ||
                program.builtin_family(*selected->first, selected->second) !=
                    BuiltinFamily::Meta ||
                (selected->second != "fields" && selected->second != "variants" &&
                 selected->second != "methods")) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` iterable must be `meta::fields<T>()`, "
                    "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                    "`m.match_fn*()`",
                    st.expr->span);
                return false;
            }
            is_variants = selected->second == "variants";
            is_methods = selected->second == "methods";
            if (is_variants) {
                if (!st.const_for->bounds.empty()) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` over `meta::variants<E>()` takes no field-type "
                        "parameter",
                        st.const_for->bounds[0].span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.expr, 1)) {
                    fail_nonthrowing(s, code, "meta::variants<E>() takes one type argument",
                                     st.expr->span);
                    return false;
                }
                target =
                    ResolveLocalType(program, unit, scopes, (*st.expr->type_args)[0].type, (*st.expr->type_args)[0].span);
                if (aborted()) {
                    return false;
                }
                if (!is_meta_enum(program, target) && !is_self_enum_ok(target)) {
                    fail_nonthrowing(s, "E0102",
                                     "type " + display_type(target) +
                                         " does not implement meta::Enum (expected an `enum`)",
                                     st.expr->span);
                    return false;
                }
                st.const_for->kind = Stmt::ConstForInfo::Kind::Variants;
            } else if (is_methods) {
                if (!st.const_for->bounds.empty()) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` over `meta::methods<T>()` takes no type parameter",
                        st.const_for->bounds[0].span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.expr, 1)) {
                    fail_nonthrowing(s, code, "meta::methods<T>() takes one type argument",
                                     st.expr->span);
                    return false;
                }
                target =
                    ResolveLocalType(program, unit, scopes, (*st.expr->type_args)[0].type, (*st.expr->type_args)[0].span);
                if (aborted()) {
                    return false;
                }
                if (!is_meta_record(program, target) && !is_self_record_ok(target)) {
                    fail_nonthrowing(
                        s, "E0102",
                        "type " + display_type(target) +
                            " does not implement meta::Record (expected a `struct` or `c "
                            "struct`)",
                        st.expr->span);
                    return false;
                }
                st.const_for->kind = Stmt::ConstForInfo::Kind::Methods;
            } else {
                if (st.const_for->bounds.size() > 1) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` takes at most one field-type parameter `<F: Bounds>`",
                        st.const_for->bounds[1].span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.expr, 1)) {
                    fail_nonthrowing(s, code, "meta::fields<T>() takes one type argument",
                                     st.expr->span);
                    return false;
                }
                target =
                    ResolveLocalType(program, unit, scopes, (*st.expr->type_args)[0].type, (*st.expr->type_args)[0].span);
                if (aborted()) {
                    return false;
                }
                if (!is_meta_record(program, target) && !is_self_record_ok(target)) {
                    fail_nonthrowing(
                        s, "E0102",
                        "type " + display_type(target) +
                            " does not implement meta::Record (expected a `struct` or `c "
                            "struct`)",
                        st.expr->span);
                    return false;
                }
                st.const_for->kind = Stmt::ConstForInfo::Kind::Fields;
            }
        }
        st.const_for->target_type = target;
        st.expr->type = Type{"void"};
        if (!st.label.Empty()) {
            for (const auto& frame : loop_breaks) {
                if (frame.label == st.label) {
                    fail_nonthrowing(
                        s, "E0911",
                        "label '" + st.label + "' shadows the label of an enclosing loop",
                        st.span);
                    return false;
                }
            }
        }
        if (is_methods) {
            const auto* method_template =
                RequireLangStruct(program, LangItem::Method, s, st.span);
            if (aborted() || !method_template) {
                return false;
            }
            const Type meth_type =
                InstantiateType(program, method_template, nullptr, {target}, &unit, st.span);
            if (aborted()) {
                return false;
            }
            st.const_for->field_type = meth_type;
            scopes.Push();
            st.name = st.const_for->var_name;
            st.type = meth_type;
            st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
            const_for_symbols[st.symbol] = ConstForHandle::Method;
            const_for_method_targets[st.symbol] = target;
            struct MethodCleanup {
                std::unordered_map<int, ConstForHandle>& syms;
                std::unordered_map<int, Type>& targets;
                int sym;
                ~MethodCleanup() {
                    syms.erase(sym);
                    targets.erase(sym);
                }
            } meth_cleanup{const_for_symbols, const_for_method_targets, st.symbol};
            struct LoopScopeGuard {
                decltype(scopes)& scopes_;
                decltype(loop_breaks)& breaks_;
                bool active = true;
                ~LoopScopeGuard() {
                    if (active) {
                        breaks_.pop_back();
                        scopes_.Pop();
                    }
                }
            } loop_scope_guard{scopes, loop_breaks};
            loop_breaks.push_back({false, false, st.label});
            statement(*st.body);
            if (aborted()) {
                return false;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            loop_scope_guard.active = false;
            if (!st.label.Empty() && !used) {
                fail_nonthrowing(
                    s, "E0912",
                    "label '" + st.label +
                        "' is never used; remove it or name it in a 'break' / 'continue'",
                    st.span);
                scopes.Pop();
                return false;
            }
            scopes.Pop();
            return false;
        }
        if (is_variants) {
            const auto* variant_template =
                RequireLangStruct(program, LangItem::Variant, s, st.span);
            if (aborted() || !variant_template) {
                return false;
            }
            const Type var_type =
                InstantiateType(program, variant_template, nullptr, {target}, &unit, st.span);
            if (aborted()) {
                return false;
            }
            st.const_for->field_type = var_type;
            scopes.Push();
            st.name = st.const_for->var_name;
            st.type = var_type;
            st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
            const_for_symbols[st.symbol] = ConstForHandle::Variant;
            const_for_variant_enums[st.symbol] = target;
            struct VariantCleanup {
                std::unordered_map<int, ConstForHandle>& syms;
                std::unordered_map<int, Type>& enums;
                int sym;
                ~VariantCleanup() {
                    syms.erase(sym);
                    enums.erase(sym);
                }
            } var_cleanup{const_for_symbols, const_for_variant_enums, st.symbol};
            struct LoopScopeGuard {
                decltype(scopes)& scopes_;
                decltype(loop_breaks)& breaks_;
                bool active = true;
                ~LoopScopeGuard() {
                    if (active) {
                        breaks_.pop_back();
                        scopes_.Pop();
                    }
                }
            } loop_scope_guard{scopes, loop_breaks};
            loop_breaks.push_back({false, false, st.label});
            statement(*st.body);
            if (aborted()) {
                return false;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            loop_scope_guard.active = false;
            if (!st.label.Empty() && !used) {
                fail_nonthrowing(
                    s, "E0912",
                    "label '" + st.label +
                        "' is never used; remove it or name it in a 'break' / 'continue'",
                    st.span);
                scopes.Pop();
                return false;
            }
            scopes.Pop();
            return false;
        }
        if (!st.const_for->bounds.empty()) {
            for (auto& p : st.const_for->bounds) {
                p.type = ScopedParameter(unit, st.span, p.name);
            }
            ResolveBounds(program, unit, st.const_for->bounds, BoundSite::kLocal);
            if (aborted()) {
                return false;
            }
        }
        GenericParam field_param;
        if (!st.const_for->bounds.empty()) {
            field_param = st.const_for->bounds[0];
        } else {
            const int field_id = symbols_.FreshId(st.span);
            if (aborted() || field_id < 0) {
                return false;
            }
            field_param.name = "$field$" + std::to_string(field_id);
            field_param.span = st.span;
            field_param.ref = true;
            field_param.linear = true;
            field_param.linear_bound = true;
            field_param.type = ScopedParameter(unit, st.span, field_param.name);
            auto traits = std::make_shared<TypeTraits>();
            traits->copyable = false;
            traits->borrows = true;
            traits->mutable_borrows = true;
            traits->share = false;
            traits->transfer = false;
            traits->reload_safe = false;
            traits->plain = false;
            traits->zero_valid = false;
            field_param.type.traits = std::move(traits);
        }
        st.const_for->param_name = field_param.name;
        if (!st.const_for->bounds.empty()) {
            if (!TypeMentionsParameter(target)) {
                if (is_variant_fields) {
                    const auto found = program.enumerations->find(target.name);
                    if (found != program.enumerations->end()) {
                        for (const auto& variant : found->second->variants) {
                            if (variant.inactive) {
                                continue;
                            }
                            for (const auto& field : variant.fields) {
                                if (const auto why = const_for_bound_miss(
                                        program, st.const_for->bounds[0], field.type);
                                    !why.empty()) {
                                    fail_nonthrowing(
                                        s, "E0806",
                                        "variant '" + variant.name + "' field '" + field.name +
                                            "' of " + display_type(target) +
                                            " does not satisfy `const for` bound '" +
                                            st.const_for->bounds[0].name + "': " + why,
                                        st.span);
                                    return false;
                                }
                            }
                        }
                    }
                } else {
                    const auto found = program.structures->find(target.name);
                    if (found != program.structures->end()) {
                        for (const auto& field : found->second->fields) {
                            if (!meta_field_visible(*found->second, field, module.name)) {
                                continue;
                            }
                            if (const auto why = const_for_bound_miss(
                                    program, st.const_for->bounds[0], field.type);
                                !why.empty()) {
                                fail_nonthrowing(
                                    s, "E0806",
                                    "field '" + field.name + "' of " + display_type(target) +
                                        " does not satisfy `const for` bound '" +
                                        st.const_for->bounds[0].name + "': " + why,
                                    st.span);
                                return false;
                            }
                        }
                    }
                }
            } else if (current_function) {
                fn_const_for_reqs.push_back({current_function, target, st.const_for->bounds[0],
                                             st.span, module.name, is_variant_fields});
            }
        }
        const auto* field_template = RequireLangStruct(program, LangItem::Field, s, st.span);
        if (aborted() || !field_template) {
            return false;
        }
        std::vector<GenericParam> loop_params;
        if (const auto* active_params = ActiveTypeParameters(program)) {
            loop_params = *active_params;
        }
        loop_params.push_back(field_param);
        struct ParamScope {
            Program& program;
            const std::vector<GenericParam>* prev;
            ~ParamScope() {
                SetActiveTypeParameters(program, prev);
            }
        } param_scope{program, ActiveTypeParameters(program)};
        SetActiveTypeParameters(program, &loop_params);
        const Type field_type = InstantiateType(program, field_template, nullptr,
                                              {target, field_param.type}, &unit, st.span);
        if (aborted()) {
            return false;
        }
        st.const_for->field_type = field_type;
        scopes.Push();
        st.name = st.const_for->var_name;
        st.type = field_type;
        st.symbol = symbols_.Bind(st.name, st.type, false, st.const_for->var_span);
        const_for_symbols[st.symbol] =
            is_variant_fields ? ConstForHandle::VariantField : ConstForHandle::StructField;
        struct SymCleanup {
            std::unordered_map<int, ConstForHandle>& set;
            int sym;
            std::vector<const GenericParam*>& cf_params;
            bool has_param = false;
            ~SymCleanup() {
                set.erase(sym);
                if (has_param) {
                    cf_params.pop_back();
                }
            }
        } sym_cleanup{const_for_symbols, st.symbol, const_for_params, false};
        if (!st.const_for->bounds.empty()) {
            const_for_params.push_back(&st.const_for->bounds[0]);
            sym_cleanup.has_param = true;
        }
        struct LoopScopeGuard {
            decltype(scopes)& scopes_;
            decltype(loop_breaks)& breaks_;
            bool active = true;
            ~LoopScopeGuard() {
                if (active) {
                    breaks_.pop_back();
                    scopes_.Pop();
                }
            }
        } loop_scope_guard{scopes, loop_breaks};
        loop_breaks.push_back({false, false, st.label});
        statement(*st.body);
        if (aborted()) {
            return false;
        }
        const bool used = loop_breaks.back().label_used;
        loop_breaks.pop_back();
        loop_scope_guard.active = false;
        if (!st.label.Empty() && !used) {
            fail_nonthrowing(
                s, "E0912",
                "label '" + st.label +
                    "' is never used; remove it or name it in a 'break' / 'continue'",
                st.span);
            scopes.Pop();
            return false;
        }
        scopes.Pop();
        return false;
    }
    case Stmt::Break:
    case Stmt::Continue:
        if (loop_breaks.empty()) {
            fail_nonthrowing(s, "E0105", "break/continue requires an enclosing loop", st.span);
            return false;
        }
        if (st.label.Empty()) {
            if (defer_depth > 0 && loop_breaks.size() <= defer_loop_floor) {
                fail_nonthrowing(s, "E0106", "break/continue cannot leave a `defer`", st.span);
                return false;
            }
            st.loop_depth = -1;
            if (st.kind == Stmt::Break) {
                loop_breaks.back().broke = true;
            }
            break;
        }
        {
            size_t target = loop_breaks.size();
            while (target > 0 && loop_breaks[target - 1].label != st.label) {
                --target;
            }
            if (target == 0) {
                fail_nonthrowing(s, "E0910", "no enclosing loop is labeled '" + st.label + "'",
                                 st.span);
                return false;
            }
            if (defer_depth > 0 && target - 1 < defer_loop_floor) {
                fail_nonthrowing(s, "E0106", "break/continue cannot leave a `defer`", st.span);
                return false;
            }
            auto& frame = loop_breaks[target - 1];
            frame.label_used = true;
            if (st.kind == Stmt::Break) {
                frame.broke = true;
            }
            st.loop_depth = static_cast<int>(target - 1);
        }
        break;
    }
    return false;
}

}  // namespace Agni
