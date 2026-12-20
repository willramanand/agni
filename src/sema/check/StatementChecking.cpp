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
    const auto* entry = Annotations::Find("runtime", "print");
    for (const auto& f : home.m_Functions) {
        if (f.m_Name != leaf) {
            continue;
        }
        for (const auto& a : f.m_Annotations) {
            if (a.m_Space != "runtime" || a.m_Name != "print" || !a.m_Text || !entry) {
                continue;
            }
            const auto at = std::ranges::find(entry->m_Choices, std::string_view(*a.m_Text));
            if (at != entry->m_Choices.end()) {
                return static_cast<uint64_t>(at - entry->m_Choices.begin());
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
    const auto prefix = home.m_Name + '.';
    for (const auto& [interface, key] : program.m_Conformances) {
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
    if ((st.m_Kind != Stmt::Kind::Expression && st.m_Kind != Stmt::Kind::Discard && st.m_Kind != Stmt::Kind::Return &&
         st.m_Kind != Stmt::Kind::Match) ||
        !st.m_Expr) {
        return false;
    }
    E* slot = &st.m_Expr;
    if (st.m_Kind == Stmt::Kind::Match) {
        if (st.m_Expr->m_Kind != Expr::Kind::Match || st.m_Expr->m_Args.empty()) {
            return false;
        }
        slot = &st.m_Expr->m_Args[0];
    }
    if ((*slot)->m_Kind == Expr::Kind::Try && (*slot)->m_Args.size() == 1) {
        slot = &(*slot)->m_Args[0];
    }
    Expr& call = **slot;
    if (call.m_Kind != Expr::Kind::Call || call.m_Args.size() != 1 || !text_operand(*call.m_Args[0]) ||
        scopes.HasLocalRoot(call.m_Text)) {
        return false;
    }
    // SA.6 slice 2 (D-C295): the callee declares the rewrite: `@runtime::print("kind")` on a
    // shipped-std fn; its module's `fmt::Handler` type is the hidden local.
    const auto member = FindModuleMember(program, unit, call.m_Text);
    if (!member) {
        return false;
    }
    const auto stream = print_stream(*member->first, member->second);
    const auto handler = stream ? print_handler_type(*member->first) : std::string{};
    if (handler.empty()) {
        return false;
    }
    std::string home;
    for (size_t i = 0; i < program.m_Units.size(); ++i) {
        if (&program.m_Units[i]->m_Module == member->first && program.m_Units[i]->m_ShippedStd) {
            home = "$print_home" + std::to_string(i);
            if (!unit.m_Imports.contains(home)) {
                if (active_body_ctx && active_body_ctx->speculative) {
                    DeferNonInstanceTask();
                    return false;
                }
                unit.m_Imports.try_emplace(home, i);
            }
        }
    }
    if (home.empty()) {
        return false;
    }
    const auto kind = *stream;
    const Span span = call.m_Span;
    const auto name = "$print" + std::to_string(print_handlers++);
    auto init = make_expr();
    init->m_Kind = Expr::Kind::Call;
    init->m_Text = home + '.' + handler + ".to";
    init->m_ModuleSegments = 1;
    init->m_Span = span;
    init->m_Args.push_back(handler_number(kind, span));
    auto binding = MakeStmt();
    binding->m_Kind = Stmt::Kind::Binding;
    binding->m_Span = span;
    binding->m_Name = name;
    binding->m_MutableBinding = true;
    binding->m_Expr = std::move(init);
    auto write = make_expr();
    write->m_Kind = Expr::Kind::Call;
    write->m_Text = name + ".try_write";
    write->m_Span = span;
    write->m_Args.push_back(std::move(call.m_Args[0]));
    *slot = std::move(write);
    Stmt block;
    block.m_Kind = Stmt::Kind::Block;
    block.m_Span = st.m_Span;
    block.m_Statements.push_back(std::move(binding));
    const bool is_inferred_return = inferred_return.site == &st;
    block.m_Statements.push_back(MakeStmt(std::move(st)));
    if (is_inferred_return) {
        inferred_return.site = block.m_Statements.back().Get();
    }
    st = std::move(block);
    return true;
}
// L1 slice 2: whether a struct type (an instance answers by its template) declares method
// `name`, without the lookup's diagnostics.
bool Checker::has_method(Type type, const std::string& name) {
    while (type.Reference() || type.m_Form == Type::Form::Owner) {
        type = *type.m_Element;
    }
    auto structure = program.m_Structures->find(type.m_Name);
    if (structure == program.m_Structures->end()) {
        return false;
    }
    const auto* named =
        structure->second->m_InstanceOf ? structure->second->m_InstanceOf : structure->second;
    const auto qualified = named->m_Name + '.' + name;
    for (const auto& target : program.m_Units) {
        if (target->m_Module.m_Name != structure->second->m_ModuleName) {
            continue;
        }
        for (const auto& f : target->m_Module.m_Functions) {
            if (f.m_Name == qualified) {
                return true;
            }
        }
    }
    const auto* methods = structure->second->m_InterfaceMethods.get();
    return methods && methods->contains(name);
}
E Checker::method_call(E receiver, const std::string& method, Span span) const {
    auto call = make_expr();
    call->m_Span = span;
    if (receiver->m_Kind == Expr::Kind::Name) {
        call->m_Kind = Expr::Kind::Call;
        call->m_Text = receiver->m_Text + "." + method;
    } else {
        call->m_Kind = Expr::Kind::MethodCall;
        call->m_Text = method;
        call->m_Args.push_back(std::move(receiver));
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
    auto& view = *st.m_Statements[at];
    const Span head = view.m_Span;
    const std::string counter = view.m_Name;
    const auto range_field = [&](const char* name, Span span) {
        auto base = make_expr();
        base->m_Kind = Expr::Kind::Name;
        base->m_Text = counter;
        base->m_Span = span;
        auto member = make_expr();
        member->m_Kind = Expr::Kind::Member;
        member->m_Text = name;
        member->m_Span = span;
        member->m_Args.push_back(std::move(base));
        return member;
    };
    view.m_MutableBinding = true;
    view.m_Expr = std::move(view.m_Expr->m_Args[0]->m_Args[0]);
    // `for (i in &r)` / a `&Range<T>` value: the counter is a copy of the range itself, so
    // `start` steps in the copy, never through the reference (E0104 otherwise).
    if (view.m_Expr->m_Kind == Expr::Kind::Borrow && view.m_Expr->m_Text == "&") {
        view.m_Expr = std::move(view.m_Expr->m_Args[0]);
    } else if (borrowed) {
        auto dereference = make_expr();
        dereference->m_Kind = Expr::Kind::Dereference;
        dereference->m_Span = view.m_Expr->m_Span;
        dereference->m_Args.push_back(std::move(view.m_Expr));
        view.m_Expr = std::move(dereference);
    }
    const std::string index_name = st.m_Statements[at + 1]->m_Name;
    if (!st.m_ForEnumerate) {
        st.m_Statements.erase(st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
    }
    auto& loop = *st.m_Statements.back();
    auto compare = make_expr();
    compare->m_Kind = Expr::Kind::Binary;
    compare->m_Text = inclusive ? "<=" : "<";
    compare->m_Span = head;
    compare->m_Args.push_back(range_field("start", head));
    compare->m_Args.push_back(range_field("end", head));
    loop.m_Condition = std::move(compare);
    loop.m_Increment->m_Place = range_field("start", head);
    auto& element = *loop.m_Body->m_Statements[0];
    if (st.m_ForEnumerate) {
        auto idx = make_expr();
        idx->m_Kind = Expr::Kind::Name;
        idx->m_Text = index_name;
        idx->m_Span = element.m_Span;
        auto pair = make_expr();
        pair->m_Kind = Expr::Kind::Initializer;
        pair->m_Text = "$tuple";
        pair->m_Span = element.m_Span;
        pair->m_FieldNames = {"0", "1"};
        pair->m_Args.push_back(std::move(idx));
        pair->m_Args.push_back(range_field("start", element.m_Span));
        element.m_Expr = std::move(pair);
        auto bump = MakeStmt();
        bump->m_Kind = Stmt::Kind::Assign;
        bump->m_Op = "+=";
        bump->m_Span = head;
        bump->m_Place = make_expr();
        bump->m_Place->m_Kind = Expr::Kind::Name;
        bump->m_Place->m_Text = index_name;
        bump->m_Place->m_Span = head;
        bump->m_Expr = make_expr();
        bump->m_Expr->m_Kind = Expr::Kind::Integer;
        bump->m_Expr->m_Text = "1";
        bump->m_Expr->m_Span = head;
        loop.m_Body->m_Statements.insert(loop.m_Body->m_Statements.begin() + 1, std::move(bump));
    } else {
        element.m_Expr = range_field("start", element.m_Span);
    }
    if (inclusive) {
        // HX1.4 (L627, L1636): a RangeInclusive value ending at the type max stops there.
        auto flag = InclusiveRangeStep(
            loop, [&](Span span) { return range_field("start", span); },
            [&](Span span) { return range_field("end", span); }, counter + "$g", head);
        st.m_Statements.insert(st.m_Statements.end() - 1, std::move(flag));
    }
}
void Checker::promote_loop_element_borrow_mut(Stmt& st) {
    if (st.m_Statements.empty() || !st.m_Statements.back() || !st.m_Statements.back()->m_Body) {
        return;
    }
    auto& loop_body = *st.m_Statements.back()->m_Body;
    if (!loop_body.m_Statements.empty() && loop_body.m_Statements[0] &&
        loop_body.m_Statements[0]->m_Expr) {
        Expr* elem = loop_body.m_Statements[0]->m_Expr.Get();
        if (st.m_ForEnumerate && elem->m_Kind == Expr::Kind::Initializer && elem->m_Args.size() == 2) {
            elem = elem->m_Args[1].Get();
        }
        if (elem && elem->m_Kind == Expr::Kind::Borrow && elem->m_Text == "&") {
            elem->m_Text = "&mut";
        }
    }
}
void Checker::for_in_form(Stmt& st, size_t at, const std::optional<Type>& told) {
    st.m_ForIn = false;
    if (!told) {
        return;
    }
    const bool told_mut = told->m_Form == Type::Form::MutableReference;
    Type base = *told;
    while (base.Reference() || base.m_Form == Type::Form::Owner) {
        base = *base.m_Element;
    }
    if (base.m_Form == Type::Form::Array) {
        if (!st.m_ForExclusive && told_mut && st.m_Statements[at] && st.m_Statements[at]->m_Expr &&
            st.m_Statements[at]->m_Expr->m_Kind == Expr::Kind::Borrow &&
            st.m_Statements[at]->m_Expr->m_Text == "&") {
            st.m_ForExclusive = true;
            st.m_Statements[at]->m_Expr->m_Text = "&mut";
            promote_loop_element_borrow_mut(st);
        }
        return;
    }
    if (base.m_Form == Type::Form::Parameter || !program.m_Structures->contains(base.m_Name)) {
        return; // views, arrays and anything else keep the index form (its errors)
    }
    const auto* range_type = program.m_Structures->at(base.m_Name);
    const bool inclusive = program.IsLangItem(LangItem::RangeInclusive, range_type);
    if (inclusive || program.IsLangItem(LangItem::Range, range_type)) {
        if (range_type->m_InstanceArgs.size() != 1 || !range_type->m_InstanceArgs[0].Integer()) {
            fail_nonthrowing(
                s, "E0102",
                "a `for` over a range needs integer bounds, found " + display_type(*told),
                st.m_Statements[at]->m_Span);
            return;
        }
        range_value_form(st, at, inclusive, told->Reference());
        return;
    }
    auto& view = *st.m_Statements[at];
    auto& receiver = view.m_Expr->m_Args[0]->m_Args[0];
    const Span head = view.m_Span;
    const bool exclusive = st.m_ForExclusive || told_mut;
    if (exclusive && !st.m_ForExclusive) {
        st.m_ForExclusive = true;
        promote_loop_element_borrow_mut(st);
    }
    E iterator;
    E place; // `&mut w` over a ref-struct iterator: `w.next()` runs on the place itself
    if (has_method(base, "next")) {
        if (exclusive && base.RefStruct()) {
            // A reference to a ref struct cannot be bound (E0902), so no `$sN = &mut w`;
            // each step borrows `w` for its `next()` call only.
            place = std::move(receiver);
        } else {
            iterator = std::move(receiver);
            if (!exclusive && iterator->m_Kind == Expr::Kind::Name &&
                iterator->m_Text.starts_with("$a")) {
                // `for (v in make())`: the call result lives in the hidden `$aN`; the loop's
                // iterator takes it over (a noncopyable iterator would otherwise be E0205).
                auto moved = make_expr();
                moved->m_Kind = Expr::Kind::Move;
                moved->m_Text = "move";
                moved->m_Span = iterator->m_Span;
                moved->m_Args.push_back(std::move(iterator));
                iterator = std::move(moved);
            }
            if (exclusive && !told_mut) {
                auto borrow = make_expr();
                borrow->m_Kind = Expr::Kind::Borrow;
                borrow->m_Text = "&mut";
                borrow->m_Span = head;
                borrow->m_Args.push_back(std::move(iterator));
                iterator = std::move(borrow);
            }
        }
    } else if (const char* slice = exclusive ? "as_mut_slice" : "as_slice";
               has_method(base, slice)) {
        view.m_Expr = method_call(std::move(receiver), slice, head);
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
    const std::string view_name = view.m_Name;
    const std::string index_name = st.m_Statements[at + 1]->m_Name;
    const bool enumerating = st.m_ForEnumerate;
    if (place) {
        // Drop the view (and index unless enumerating); the loop statement slides into `at`.
        const auto first = st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at);
        st.m_Statements.erase(first, first + (enumerating ? 1 : 2));
    } else {
        view.m_MutableBinding = true;
        view.m_Expr = std::move(iterator);
        if (!enumerating) {
            st.m_Statements.erase(st.m_Statements.begin() + static_cast<std::ptrdiff_t>(at) + 1);
        }
    }
    auto& loop = *st.m_Statements.back();
    auto truth = make_expr();
    truth->m_Kind = Expr::Kind::Boolean;
    truth->m_Text = "true";
    truth->m_Span = head;
    loop.m_Condition = std::move(truth);
    loop.m_Increment = nullptr;
    auto& body = *loop.m_Body;
    auto element = std::move(body.m_Statements[0]);
    std::vector<S> tail_parts;
    for (size_t k = 1; k + 1 < body.m_Statements.size(); ++k) {
        tail_parts.push_back(std::move(body.m_Statements[k]));
    }
    auto user = std::move(body.m_Statements.back());
    auto step = MakeStmt();
    step->m_Kind = Stmt::Kind::IfLet;
    const bool wrap_body = enumerating || element->m_Destructure || !tail_parts.empty();
    const std::string iter_item = wrap_body ? (view_name + "$it") : element->m_Name.Str();
    step->m_Name = iter_item;
    step->m_Span = {element->m_Span.m_Start, user->m_Span.m_End};
    auto name = make_expr();
    name->m_Kind = Expr::Kind::Name;
    name->m_Text = view_name;
    name->m_Span = element->m_Span;
    step->m_Condition =
        method_call(place ? std::move(place) : std::move(name), "next", element->m_Span);
    if (wrap_body) {
        auto wrapped = MakeStmt();
        wrapped->m_Kind = Stmt::Kind::Block;
        wrapped->m_Span = user->m_Span;
        auto item_name = make_expr();
        item_name->m_Kind = Expr::Kind::Name;
        item_name->m_Text = iter_item;
        item_name->m_Span = element->m_Span;
        auto moved_item = make_expr();
        moved_item->m_Kind = Expr::Kind::Move;
        moved_item->m_Text = "move";
        moved_item->m_Span = element->m_Span;
        moved_item->m_Args.push_back(std::move(item_name));
        if (enumerating) {
            auto idx = make_expr();
            idx->m_Kind = Expr::Kind::Name;
            idx->m_Text = index_name;
            idx->m_Span = element->m_Span;
            auto pair = make_expr();
            pair->m_Kind = Expr::Kind::Initializer;
            pair->m_Text = "$tuple";
            pair->m_Span = element->m_Span;
            pair->m_FieldNames = {"0", "1"};
            pair->m_Args.push_back(std::move(idx));
            pair->m_Args.push_back(std::move(moved_item));
            element->m_Expr = std::move(pair);
        } else {
            element->m_Expr = std::move(moved_item);
        }
        wrapped->m_Statements.push_back(std::move(element));
        for (auto& part : tail_parts) {
            wrapped->m_Statements.push_back(std::move(part));
        }
        if (enumerating) {
            auto bump = MakeStmt();
            bump->m_Kind = Stmt::Kind::Assign;
            bump->m_Op = "+=";
            bump->m_Span = head;
            bump->m_Place = make_expr();
            bump->m_Place->m_Kind = Expr::Kind::Name;
            bump->m_Place->m_Text = index_name;
            bump->m_Place->m_Span = head;
            bump->m_Expr = make_expr();
            bump->m_Expr->m_Kind = Expr::Kind::Integer;
            bump->m_Expr->m_Text = "1";
            bump->m_Expr->m_Span = head;
            wrapped->m_Statements.push_back(std::move(bump));
        }
        wrapped->m_Statements.push_back(std::move(user));
        step->m_Body = std::move(wrapped);
    } else {
        step->m_Body = std::move(user);
    }
    auto brk = MakeStmt();
    brk->m_Kind = Stmt::Kind::Break;
    brk->m_Span = head;
    auto stop = MakeStmt();
    stop->m_Kind = Stmt::Kind::Block;
    stop->m_Span = head;
    stop->m_Statements.push_back(std::move(brk));
    step->m_Otherwise = std::move(stop);
    body.m_Statements.clear();
    body.m_Statements.push_back(std::move(step));
}
void Checker::reject_ignored_result(const Stmt& st,
                                        std::optional<size_t> try_group_end) {
    const bool match = st.m_Kind == Stmt::Kind::Match;
    const auto span = st.m_Span;
    auto diagnostic = diagnostic_rules::error(
        s, match ? diagnostic_rules::ignored_match : diagnostic_rules::ignored_result, span,
        match ? "the result of this match must be handled or explicitly discarded"
              : "a result must be handled, propagated, returned, or explicitly discarded",
        match ? "ignore-match" : "ignore",
        "Handle the failure locally, or review whether it should leave this function or be "
        "ignored.");
    const auto& type = st.m_Expr->m_Type;
    // Only written statements accept prefixes. Do not discard a Linear payload
    // or turn a synthetic match, yield or expression body into a statement.
    if (current_function && !current_function->m_ExpressionBody && !st.m_IfLetPattern &&
        span.m_Start < span.m_End && span.m_End <= s.m_Text.size() &&
        (match || s.m_Text[span.m_End - 1] == ';')) {
        const auto hash =
            program.m_CheckIndex ? program.m_CheckIndex->EditHash(s) : sha256_hex(s.m_Text);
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
        if (result.m_Form == Type::Form::Result && result.m_Error && type.m_Form == Type::Form::Result &&
            type.m_Error && !type.m_Element->ContainsResult() &&
            !type.m_Element->ContainsLinear() &&
            (*result.m_Error == *type.m_Error ||
             direct_wrap(wrapping_enum(*result.m_Error), *type.m_Error) >= 0)) {
            offer("Propagate error with 'try'", "try ", try_group_end);
        }
        if (!type.ContainsLinear()) {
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
    switch (st.m_Kind) {
    case Stmt::Kind::Block: {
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
        const DepthRestore depth(unsafe_depth, unsafe_depth + (st.m_UnsafeBlock ? 1 : 0));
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
        if (st.m_RangeFor && st.m_Statements.size() >= 3 &&
            st.m_Statements[0]->m_Kind == Stmt::Kind::Binding &&
            st.m_Statements[1]->m_Kind == Stmt::Kind::Binding && !st.m_Statements[0]->m_Annotation &&
            !st.m_Statements[1]->m_Annotation && st.m_Statements.back()->m_Kind == Stmt::Kind::For &&
            st.m_Statements.back()->m_Body && st.m_Statements.back()->m_Body->m_Statements.size() >= 2 &&
            st.m_Statements.back()->m_Body->m_Statements[0]->m_Kind == Stmt::Kind::Binding) {
            auto is_nonneg_untyped_lit = [](const Expr* ex) {
                return ex && ex->m_Kind == Expr::Kind::Integer &&
                       ex->m_Literal == Expr::Literal::Number && !ex->m_Constant;
            };
            if (is_nonneg_untyped_lit(st.m_Statements[0]->m_Expr.Get()) &&
                is_nonneg_untyped_lit(st.m_Statements[1]->m_Expr.Get())) {
                const std::string& loop_var = st.m_Statements.back()->m_Body->m_Statements[0]->m_Name;
                const auto expr_has_var = [&](auto& self, const Expr* ex) -> bool {
                    if (!ex || ex->m_Kind == Expr::Kind::Cast) {
                        return false;
                    }
                    if (ex->m_Kind == Expr::Kind::Name && ex->m_Text == loop_var) {
                        return true;
                    }
                    if (ex->m_Kind == Expr::Kind::Unary &&
                        (ex->m_Text == "-" || ex->m_Text == "+" || ex->m_Text == "~")) {
                        return !ex->m_Args.empty() && self(self, ex->m_Args[0].Get());
                    }
                    if (ex->m_Kind == Expr::Kind::Binary &&
                        (ex->m_Text == "+" || ex->m_Text == "-" || ex->m_Text == "*" ||
                         ex->m_Text == "/" || ex->m_Text == "%" || ex->m_Text == "&" ||
                         ex->m_Text == "|" || ex->m_Text == "^" || ex->m_Text == "<<" ||
                         ex->m_Text == ">>")) {
                        return ex->m_Args.size() >= 2 &&
                               (self(self, ex->m_Args[0].Get()) || self(self, ex->m_Args[1].Get()));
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
                    if (e->m_Kind == Expr::Kind::Name || e->m_Kind == Expr::Kind::Call) {
                        const auto root =
                            std::string_view(e->m_Text).substr(0, e->m_Text.find('.'));
                        if (root == loop_var ||
                            std::ranges::find(locals, root) != locals.end()) {
                            return true;
                        }
                    }
                    return std::ranges::any_of(
                        e->m_Args, [&](const auto& arg) { return self(self, arg.Get()); });
                };
                std::function<bool(const Expr*)> expr_uses_idx;
                std::function<bool(const Stmt*)> stmt_uses_idx;
                expr_uses_idx = [&](const Expr* ex) -> bool {
                    if (!ex || aborted()) {
                        return false;
                    }
                    if (ex->m_Kind == Expr::Kind::Index && ex->m_Args.size() >= 2 &&
                        std::any_of(ex->m_Args.begin() + 1, ex->m_Args.end(), [&](const auto& arg) {
                            return expr_has_var(expr_has_var, arg.Get());
                        })) {
                        if (uses_local(uses_local, ex->m_Args[0].Get())) {
                            return true;
                        }
                        bool idx_type_usize = true;
                        const auto base_hint = hint(ex->m_Args[0]);
                        if (aborted()) {
                            return false;
                        }
                        if (base_hint) {
                            Type base = *base_hint;
                            while (base.Reference() || base.m_Form == Type::Form::Owner) {
                                base = *base.m_Element;
                            }
                            if (user_operand(base) && !DistinctStructure(program, base)) {
                                idx_type_usize = false;
                                if (const Interface* iface =
                                        program.LangInterface(LangItem::Index)) {
                                    const auto key = ConformanceKey(program, base);
                                    for (auto it = program.m_ConformanceMethods.lower_bound(
                                             {iface, key, "", ""});
                                         it != program.m_ConformanceMethods.end() &&
                                         std::get<0>(it->first) == iface &&
                                         std::get<1>(it->first) == key;
                                         ++it) {
                                        if (std::get<3>(it->first) == "index" &&
                                            it->second.first &&
                                            it->second.first->m_Parameters.size() >= 2 &&
                                            it->second.first->m_Parameters[1].m_Type ==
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
                    for (const auto& a : ex->m_Args) {
                        if (expr_uses_idx(a.Get())) {
                            return true;
                        }
                    }
                    for (const auto& arm : ex->m_Arms) {
                        if (!arm) {
                            continue;
                        }
                        if (std::ranges::find(arm->m_Bindings, loop_var) != arm->m_Bindings.end()) {
                            continue;
                        }
                        const auto mark = locals.size();
                        locals.insert(locals.end(), arm->m_Bindings.begin(), arm->m_Bindings.end());
                        if (expr_uses_idx(arm->m_Guard.Get()) || expr_uses_idx(arm->m_Expr.Get()) ||
                            stmt_uses_idx(arm->m_Body.Get())) {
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
                    if (snode->m_Kind == Stmt::Kind::Block) {
                        const auto mark = locals.size();
                        for (const auto& sub : snode->m_Statements) {
                            if (!sub) {
                                continue;
                            }
                            if (sub->m_Kind == Stmt::Kind::Binding) {
                                if (expr_uses_idx(sub->m_Expr.Get())) {
                                    return true;
                                }
                                if (sub->m_Name == loop_var) {
                                    break;
                                }
                                locals.push_back(sub->m_Name);
                                continue;
                            }
                            if (stmt_uses_idx(sub.Get())) {
                                return true;
                            }
                        }
                        locals.resize(mark);
                        return false;
                    }
                    if (expr_uses_idx(snode->m_Expr.Get()) ||
                        expr_uses_idx(snode->m_Condition.Get()) ||
                        expr_uses_idx(snode->m_Place.Get())) {
                        return true;
                    }
                    if (snode->m_Kind == Stmt::Kind::IfLet) {
                        if (snode->m_Name != loop_var) {
                            locals.push_back(snode->m_Name);
                            if (stmt_uses_idx(snode->m_Body.Get())) {
                                return true;
                            }
                            locals.pop_back();
                        }
                        return stmt_uses_idx(snode->m_Otherwise.Get());
                    }
                    return stmt_uses_idx(snode->m_Init.Get()) ||
                           stmt_uses_idx(snode->m_Body.Get()) ||
                           stmt_uses_idx(snode->m_Otherwise.Get()) ||
                           stmt_uses_idx(snode->m_Increment.Get());
                };
                const bool uses_idx =
                    stmt_uses_idx(st.m_Statements.back()->m_Body->m_Statements[1].Get());
                if (aborted()) {
                    return false;
                }
                if (uses_idx) {
                    st.m_Statements[0]->m_Annotation = Type{"usize"};
                    st.m_Statements[1]->m_Annotation = Type{"usize"};
                }
            }
        }
        for (size_t i = 0; i < st.m_Statements.size(); ++i) {
            if (st.m_ForIn && i == 0 && !st.m_Statements[0]->m_Name.StartsWith("$a")) {
                const auto iter_hint = hint(st.m_Statements[0]->m_Expr->m_Args[0]->m_Args[0]);
                if (aborted()) {
                    return false;
                }
                for_in_form(st, 0, iter_hint);
                if (aborted()) {
                    return false;
                }
            } else if (st.m_ForIn && i == 1) {
                for_in_form(st, 1, st.m_Statements[0]->m_Type);
                if (aborted()) {
                    return false;
                }
            }
            auto& child = st.m_Statements[i];
            exit_guard.clear();
            const size_t form_mark = statement_forms.size();
            bool r = statement(*child);
            if (aborted()) {
                return false;
            }
            returned = returned || r;
            if (child->m_Destructure && child->m_Destructure->m_AllowRef &&
                child->m_Type.Reference()) {
                const std::string ref_op =
                    child->m_Type.m_Form == Type::Form::MutableReference ? "&mut" : "&";
                int nest_depth = 1;
                for (size_t j = i + 1; j < st.m_Statements.size() && nest_depth > 0; ++j) {
                    auto& part = *st.m_Statements[j];
                    if (part.m_Destructure) {
                        ++nest_depth;
                    }
                    if (part.m_DestructureEnd) {
                        --nest_depth;
                        continue;
                    }
                    if (part.m_Kind == Stmt::Kind::Binding && part.m_Expr &&
                        part.m_Expr->m_Kind == Expr::Kind::Move && !part.m_Expr->m_Args.empty() &&
                        part.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Member &&
                        part.m_Expr->m_Args[0]->m_Args[0]->m_Kind == Expr::Kind::Name &&
                        part.m_Expr->m_Args[0]->m_Args[0]->m_Text == child->m_Name) {
                        auto borrow = make_expr();
                        borrow->m_Kind = Expr::Kind::Borrow;
                        borrow->m_Text = ref_op;
                        borrow->m_Span = part.m_Expr->m_Span;
                        borrow->m_Args.push_back(std::move(part.m_Expr->m_Args[0]));
                        part.m_Expr = std::move(borrow);
                    }
                }
            }
            if (child->m_Kind == Stmt::Kind::If && !exit_guard.empty()) {
                feature_guards.push_back(std::move(exit_guard));
                exit_guard.clear();
            }
            if (st.m_RangeFor && i == 0 && st.m_Statements[1]->m_Kind == Stmt::Kind::Binding) {
                // L1 (D-C264): a range `for` counts in one integer type; the second bound
                // takes the first one's (the parser puts a literal bound second).
                if (!child->m_Type.Integer()) {
                    fail_nonthrowing(s, "E0102",
                                     "a range `for` needs integer bounds, found " +
                                         display_type(child->m_Type),
                                     child->m_Span);
                    return false;
                }
                if (!st.m_Statements[1]->m_Annotation) {
                    st.m_Statements[1]->m_Annotation = child->m_Type;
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
    case Stmt::Kind::Binding:
        if (st.m_AsyncLet) {
            if (!current_function || !current_function->m_AsyncFunction) {
                fail_nonthrowing(s, "E0920", "`async let` is allowed only in an `async fn`",
                                 st.m_Span);
                return false;
            }
            if (defer_depth > 0) {
                fail_nonthrowing(s, "E0901", "`async let` is not allowed inside `defer`",
                                 st.m_Span);
                return false;
            }
        }
        if (st.m_Annotation) {
            st.m_Annotation = ResolveLocalType(program, unit, scopes, *st.m_Annotation, st.m_Span);
            if (aborted()) {
                return false;
            }
        }
        if (!st.m_Expr) {
            // D1121: a `let` set by the statement form of its `if` initializer (an
            // instance recheck sees it again).
            st.m_Type = *st.m_Annotation;
            st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, true, st.m_Span);
            break;
        }
        expression(st.m_Expr, st.m_AsyncLet ? std::nullopt : st.m_Annotation);
        if (aborted()) {
            return false;
        }
        st.m_Type = st.m_Expr->m_Type;
        if (st.m_Destructure) {
            CheckDestructure(program, unit, s, scopes, st);
            if (aborted()) {
                return false;
            }
        }
        // DF.3b slice 7 (D769): a local may hold a reference to a borrow-carrying value
        // (`let rr = &r`); each use of rr reads r's loans (borrow_cfg referents). Nested
        // forms (`(&R)?`, `&R[2]`, `& &R`) stay E0902 (D745: two-level loans at the top).
        if (ReferencesBorrowing(st.m_Type) && !(st.m_Type.Reference() && st.m_Type.m_Element &&
                                               !ReferencesBorrowing(*st.m_Type.m_Element))) {
            record_rule_failure(
                *this, s, diagnostic_rules::nested_binding, st.m_Span,
                "a reference to a ref struct can only be held at the top level", "bind",
                "The checker cannot track the inner loans of a nested reference. Keep "
                "the reference in a top-level local (for example, `let r = &v;`) and "
                "use that binding directly.",
                st.m_Name,
                {{"expression", st.m_Expr->m_Span,
                  "this initializer nests a reference to a value carrying borrows"}});
            return false;
        }
        if (st.m_AsyncLet) {
            Type out_type;
            InternedString out_link;
            std::shared_ptr<const InstanceCall> out_call;
            resolve_operation(st.m_Type, st.m_Span, st.m_Expr->m_Span, "async let", out_type, out_link,
                              out_call);
            if (aborted()) {
                return false;
            }
            if (out_type.ContainsLinear() || HoldsLinearParameter(program, out_type)) {
                FailUnconsumed(program, s,
                    out_type,
                    "`async let` cannot bind an operation whose output is linear; `await` it "
                    "directly",
                    st.m_Expr->m_Span, st.m_Expr.Get(), "async let");
                return false;
            }
            if (st.m_Annotation && out_type != *st.m_Annotation) {
                fail_nonthrowing(s, "E0102",
                                 "expected " + display_type(*st.m_Annotation) + ", found " +
                                     display_type(out_type),
                                 st.m_Expr->m_Span);
                return false;
            }
            st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, st.m_MutableBinding, st.m_Span);
            async_let_polls[st.m_Symbol] = out_link;
            st.m_Condition = make_async_let_condition(std::move(out_type), out_link,
                                                    std::move(out_call), st.m_Span);
            if (aborted()) {
                return false;
            }
            break;
        }
        st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, st.m_MutableBinding, st.m_Span);
        break;
    case Stmt::Kind::Expression: {
        // A prefix binds more tightly than a binary operator or cast. Save
        // the written operand limit before checking can lower an operator
        // to a call. The closing parenthesis precedes trailing comments.
        std::optional<size_t> try_group_end;
        if (!st.m_Expr->m_Parenthesized &&
            (st.m_Expr->m_Kind == Expr::Kind::Binary || st.m_Expr->m_Kind == Expr::Kind::Cast)) {
            try_group_end = st.m_Expr->m_Span.m_End;
        }
        assert_statement = st.m_Expr.Get();
        expression(st.m_Expr);
        assert_statement = nullptr;
        if (aborted()) {
            return false;
        }
        if (inferred_return.site == &st && st.m_Expr->m_Type.m_Name != "void") {
            if (inferred_return.void_return) {
                fail_nonthrowing(s, "E0102",
                                 "return requires a " + display_type(st.m_Expr->m_Type) + " value",
                                 *inferred_return.void_return);
                return false;
            }
            if (st.m_Expr->m_Type.ContainsBorrow()) {
                record_rule_failure(
                    *this, s, diagnostic_rules::borrow_closure_result, st.m_Span,
                    "a closure returning a borrow needs an explicit result type "
                    "and a source for the returned borrow",
                    "return",
                    "Declare a borrowed result type and its input source, or return an owned "
                    "value.",
                    {},
                    {{"loan", st.m_Expr->m_Span, "this expression produces the borrowed result"}});
                return false;
            }
            current_function->m_Result = st.m_Expr->m_Type;
            move_return_value(st.m_Expr);
            if (aborted()) {
                return false;
            }
            st.m_Kind = Stmt::Kind::Return;
            return true;
        }
        if (st.m_Expr->m_Type.ContainsResult()) {
            reject_ignored_result(st, try_group_end);
            return false;
        } else if (st.m_Expr->m_Type.ContainsLinear()) {
            FailUnconsumed(program, s, st.m_Expr->m_Type, "a linear value is never consumed", st.m_Span,
                            st.m_Expr.Get(), "ignore");
            return false;
        }
        // H2.1d: a statement call to a `never` fn ends the path, like `while (true)`.
        return st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Terminates;
    }
    case Stmt::Kind::Discard:
        expression(st.m_Expr);
        if (aborted()) {
            return false;
        }
        if (st.m_ConsumeSelf) {
            if (current_function && current_function->m_AsyncFunction) {
                fail_nonthrowing(s, "E0901",
                                 "'consume self;' is not supported inside an async function",
                                 st.m_Span);
                return false;
            }
            if (!current_function || !current_function->m_Receiver ||
                st.m_Expr->m_Kind != Expr::Kind::Name || st.m_Expr->m_Text != "self") {
                fail_nonthrowing(s, "E0102",
                                 "'consume self;' requires a by-value 'self' receiver", st.m_Span);
                return false;
            }
            const Type& self_type = st.m_Expr->m_Type;
            if (self_type.Reference() || self_type.m_Form != Type::Form::Named ||
                self_type.m_Form == Type::Form::Owner) {
                fail_nonthrowing(s, "E0102",
                                 "'consume self;' requires an owned by-value 'self' receiver",
                                 st.m_Span);
                return false;
            }
            const auto found = program.m_Structures->find(self_type.m_Name.Str());
            if (found == program.m_Structures->end() || found->second->m_Tuple) {
                fail_nonthrowing(s, "E0102", "'consume self;' requires a struct receiver",
                                 st.m_Span);
                return false;
            }
            const Structure& structure = *found->second;
            if (structure.m_ModuleName != module.m_Name) {
                if (structure.m_Linear || (self_type.m_Traits && self_type.m_Traits->m_LinearRoot)) {
                    FailForeignDestructure(program, s,
                        self_type,
                        "'consume self;' is only allowed in the type's defining module",
                        st.m_Span);
                    return false;
                }
                fail_nonthrowing(s, "E0206",
                                 "'consume self;' on '" + structure.m_Name +
                                     "' would skip its destructor; only its defining module may",
                                 st.m_Span);
                return false;
            }
            break;
        }
        // R4-4: a destructuring `let` end marker ends its value (fields moved out).
        if (!st.m_DestructureEnd && st.m_Expr->m_Type.ContainsLinear()) {
            // DF.4a (spec 9 Linear): only a move ends a linear value.
            FailUnconsumed(program, s, st.m_Expr->m_Type, "`discard` cannot end a linear value", st.m_Span,
                            st.m_Expr.Get(), "discard");
            return false;
        }
        break;
    case Stmt::Kind::Match:
        check_match(*st.m_Expr, {}, true);
        if (aborted()) {
            return false;
        }
        if (st.m_Expr->m_Type.ContainsResult()) {
            reject_ignored_result(st);
            return false;
        } else if (st.m_Expr->m_Type.ContainsLinear()) {
            FailUnconsumed(program, s, st.m_Expr->m_Type, "the linear value of this match is never consumed",
                            st.m_Span, st.m_Expr.Get(), "ignore-match");
            return false;
        }
        return st.m_Expr->m_Terminates;
    case Stmt::Kind::Defer: {
        if (!st.m_Body) {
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
        statement(*st.m_Body);
        if (aborted()) {
            return false;
        }
        if (statement_forms.size() > form_mark) {
            if (st.m_Body->m_Kind != Stmt::Kind::Block) {
                auto wrapper = MakeStmt();
                wrapper->m_Kind = Stmt::Kind::Block;
                wrapper->m_Span = st.m_Body->m_Span;
                wrapper->m_Statements.push_back(std::move(st.m_Body));
                st.m_Body = std::move(wrapper);
            }
            if_statement_form(*st.m_Body, 0, form_mark);
            if (aborted()) {
                return false;
            }
        }
        break;
    }
    case Stmt::Kind::Assign: {
        {
            PlaceMark target{place_operands, st.m_Place.Get()};
            expression(st.m_Place);
        }
        if (aborted()) {
            return false;
        }
        if (!st.m_Place->m_IsPlace) {
            fail_nonthrowing(s, "E0106", "assignment requires an addressable place",
                             st.m_Place->m_Span);
            return false;
        }
        // c7 slice 4: `a[i] = v` / `a[i] op= v` write through `a.index_mut(i)`.
        if (!st.m_Place->m_MutablePlace) {
            const bool is_mut_index = mutable_index(*st.m_Place);
            if (aborted()) {
                return false;
            }
            if (!is_mut_index) {
                const Expr* root = st.m_Place.Get();
                while ((root->m_Kind == Expr::Kind::Member || root->m_Kind == Expr::Kind::Index) &&
                       !root->m_Args[0]->m_Type.Reference()) {
                    root = root->m_Args[0].Get();
                }
                if (root->m_Kind == Expr::Kind::Dereference &&
                    root->m_Args[0]->m_Type.m_Form == Type::Form::ConstPointer) {
                    fail_nonthrowing(s, "E0104", "cannot write through a `const T*`; use a `T*`",
                                     st.m_Place->m_Span);
                    return false;
                }
                if (foreign_root(*st.m_Place) >= 0) {
                    fail_nonthrowing(
                        s, "E0602",
                        "cannot assign to read-only C storage (`extern C let`); declare it "
                        "`extern C var`",
                        st.m_Place->m_Span);
                    return false;
                }
                if (root->m_Kind == Expr::Kind::Name && root->m_LinkName.StartsWith("crux_static_")) {
                    // H4.3 (spec 4): no `static mut`; T's own API mutates it.
                    fail_nonthrowing(
                        s, "E0862",
                        "a static is never assigned; mutate it through its type's API "
                        "(`Atomic`, `Mutex`, ..)",
                        st.m_Place->m_Span);
                    return false;
                }
                fail_nonthrowing(s, "E0104", "cannot assign through an immutable place",
                                 st.m_Place->m_Span);
                return false;
            }
        }
        st.m_Type = st.m_Place->m_Type;
        // DF.2 (D128): a borrow stored through a reference to a ref struct may carry only
        // the loans the referent already holds there; src/borrow checks it (E0204).
        st.m_ValueFirst = through_index_mut(st.m_Place.Get());
        if (st.m_Op != "=") {
            auto bin = make_expr();
            bin->m_Kind = Expr::Kind::Binary;
            bin->m_Text = st.m_Op.Substr(0, st.m_Op.Size() - 1);
            bin->m_Span = st.m_Span;
            auto name = make_expr();
            name->m_Kind = Expr::Kind::PlaceValue;
            name->m_Type = st.m_Type;
            name->m_Span = st.m_Span;
            bin->m_Args.push_back(std::move(name));
            bin->m_Args.push_back(std::move(st.m_Expr));
            st.m_Expr = std::move(bin);
        }
        expression(st.m_Expr, st.m_Type);
        if (aborted()) {
            return false;
        }
        // `f |= x` on a c enum: distinct_compare wrapped the Binary back into the enum type
        // (checked above). The compound statement (borrowing, lowering) reads args[1] of a
        // Binary and the old value from the place, so it keeps the repr-typed Binary: the
        // same IR integer as the enum.
        if (st.m_Op != "=" && st.m_Expr->m_Kind == Expr::Kind::PointerMethod &&
            st.m_Expr->m_Text == "distinct_repr" && st.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Binary) {
            st.m_Expr = std::move(st.m_Expr->m_Args[0]);
        }
        if (st.m_ValueFirst && st.m_Op != "=" && st.m_Expr->m_Kind == Expr::Kind::Call) {
            st.m_Expr->m_OperandsFirst = true; // `a[i] op= v` on a user type: v before the place
        }
        bit_constant(st.m_Place->m_BitWidth, st.m_Type, *st.m_Expr);
        if (aborted()) {
            return false;
        }
        break;
    }
    case Stmt::Kind::Return:
        if (defer_depth > 0) {
            fail_nonthrowing(s, "E0106", "`return` cannot leave a `defer`", st.m_Span);
            return false;
        }
        if (current_function && current_function->m_NeverResult) {
            fail_nonthrowing(s, "E0815", "a `never` function cannot return", st.m_Span);
            return false;
        }
        if (inferred_return.site && !inferred_return.void_return) {
            inferred_return.void_return = st.m_Span;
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
        if (st.m_Expr) {
            site_expression(st.m_Expr, result);
            if (aborted()) {
                return false;
            }
            move_return_value(st.m_Expr);
            if (aborted()) {
                return false;
            }
        } else if (result.m_Name != "void") {
            fail_nonthrowing(s, "E0102", "return requires a " + result.m_Name + " value", st.m_Span);
            return false;
        }
        return true;
    case Stmt::Kind::If: {
        expression(st.m_Condition, Type{"bool"});
        if (aborted()) {
            return false;
        }
        // H7.4: `if (arch::has_feature("x") && ..)` enables x in its then-block only.
        std::vector<std::string> guard;
        feature_guard_names(*st.m_Condition, guard);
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
        bool a = statement(*st.m_Body);
        if (aborted()) {
            return false;
        }
        if (guarded) {
            feature_guards.pop_back();
            fg.active = false;
        }
        bool b = st.m_Otherwise ? statement(*st.m_Otherwise) : false;
        if (aborted()) {
            return false;
        }
        // H7.4 slice 2: the then-block never falls through, so the rest of the enclosing
        // block runs only with the condition false (read by Stmt::Kind::Block).
        exit_guard.clear();
        if (a && !st.m_Otherwise) {
            feature_exit_names(*st.m_Condition, exit_guard);
        }
        return a && b;
    }
    case Stmt::Kind::IfLet: {
        expression(st.m_Condition);
        if (aborted()) {
            return false;
        }
        const auto& scrutinee = st.m_Condition->m_Type;
        // Spec l.263: a borrowed scrutinee (`&opt`, `&mut opt`, or any `&T?` / `&mut T?`
        // value) binds the payload as `&T` / `&mut T`; a value scrutinee binds it by value.
        const bool borrowed =
            scrutinee.Reference() && scrutinee.m_Element->m_Form == Type::Form::Optional;
        if (scrutinee.m_Form != Type::Form::Optional && !borrowed) {
            fail_nonthrowing(s, "E0102", "if let requires an optional scrutinee",
                             st.m_Condition->m_Span);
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
        st.m_Type = borrowed ? Type::Compose(scrutinee.m_Form, *scrutinee.m_Element->m_Element)
                           : *scrutinee.m_Element;
        ChargeValueResults(program, s, st.m_Type, st.m_Span);
        if (aborted()) {
            return false;
        }
        st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, false, st.m_Span);
        bool a = statement(*st.m_Body, false);
        if (aborted()) {
            return false;
        }
        scopes.Pop();
        iflet_scope.active = false;
        bool b = st.m_Otherwise ? statement(*st.m_Otherwise) : false;
        if (aborted()) {
            return false;
        }
        return a && b;
    }
    case Stmt::Kind::While:
    case Stmt::Kind::For: {
        scopes.Push();
        struct ScopePop {
            decltype(scopes)& s;
            ~ScopePop() { s.Pop(); }
        } loop_scope{scopes};
        if (st.m_Init) {
            statement(*st.m_Init);
            if (aborted()) {
                return false;
            }
        }
        if (st.m_Condition) {
            expression(st.m_Condition, Type{"bool"});
            if (aborted()) {
                return false;
            }
        }
        if (!st.m_Label.Empty()) {
            for (const auto& frame : loop_breaks) {
                if (frame.label == st.m_Label) {
                    fail_nonthrowing(
                        s, "E0911",
                        "label '" + st.m_Label + "' shadows the label of an enclosing loop",
                        st.m_Span);
                    return false;
                }
            }
        }
        loop_breaks.push_back({false, false, st.m_Label});
        struct LoopPop {
            decltype(loop_breaks)& breaks;
            bool active = true;
            ~LoopPop() {
                if (active) {
                    breaks.pop_back();
                }
            }
        } loop_pop{loop_breaks};
        statement(*st.m_Body);
        if (aborted()) {
            return false;
        }
        if (st.m_Increment) {
            statement(*st.m_Increment);
            if (aborted()) {
                return false;
            }
        }
        const bool broke = loop_breaks.back().broke;
        const bool used = loop_breaks.back().label_used;
        loop_breaks.pop_back();
        loop_pop.active = false;
        if (!st.m_Label.Empty() && !used) {
            fail_nonthrowing(s, "E0912",
                             "label '" + st.m_Label +
                                 "' is never used; remove it or name it in a 'break' / 'continue'",
                             st.m_Span);
            return false;
        }
        // Only a literal `while (true)` (parentheses allowed) without a break targeting it
        // never completes normally; other constant conditions are not inferred.
        return st.m_Kind == Stmt::Kind::While && st.m_Condition && st.m_Condition->m_Kind == Expr::Kind::Boolean &&
               st.m_Condition->m_Text == "true" && !broke;
    }
    case Stmt::Kind::ConstFor: {
        if (auto* ctx = active_body_ctx) {
            ctx->has_const_for = true;
        } else {
            program.m_HasConstFor = true;
        }
        if (!st.m_ConstFor) {
            return false;
        }
        if (active_body_ctx && active_body_ctx->speculative) {
            st.m_ConstFor = std::make_shared<Stmt::ConstForInfo>(*st.m_ConstFor);
        }
        std::optional<Binding> found_var;
        bool is_variant_fields = false;
        int match_fn_arity = -1;
        if (st.m_Expr) {
            std::string recv_name;
            Span recv_span = st.m_Expr->m_Span;
            std::string mname;
            if (st.m_Expr->m_Kind == Expr::Kind::MethodCall && st.m_Expr->m_Args.size() == 1 &&
                st.m_Expr->m_Args[0]->m_Kind == Expr::Kind::Name) {
                recv_name = st.m_Expr->m_Args[0]->m_Text;
                recv_span = st.m_Expr->m_Args[0]->m_Span;
                mname = st.m_Expr->m_Text;
            } else if (st.m_Expr->m_Kind == Expr::Kind::Call && st.m_Expr->m_Args.empty()) {
                const auto dot = st.m_Expr->m_Text.rfind('.');
                if (dot != std::string::npos && scopes.HasLocalRoot(st.m_Expr->m_Text)) {
                    recv_name = st.m_Expr->m_Text.substr(0, dot);
                    mname = st.m_Expr->m_Text.substr(dot + 1);
                }
            }
            if (!mname.empty() && mname == "fields" && !st.m_Expr->m_TypeArgs) {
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
                        st.m_Expr->m_Span);
                    return false;
                }
                if (st.m_Expr->m_Kind == Expr::Kind::Call) {
                    auto obj = make_expr();
                    obj->m_Kind = Expr::Kind::Name;
                    obj->m_Text = recv_name;
                    obj->m_Span = recv_span;
                    st.m_Expr->m_Text = mname;
                    st.m_Expr->m_Kind = Expr::Kind::MethodCall;
                    st.m_Expr->m_Args.push_back(std::move(obj));
                }
                st.m_Expr->m_Args[0]->m_Symbol = found_var->id;
                st.m_Expr->m_Args[0]->m_Type = found_var->type;
            }
        }
        if (match_fn_arity >= 0) {
            if (const auto* code =
                    BuiltinArgumentError(*st.m_Expr, static_cast<size_t>(match_fn_arity))) {
                fail_nonthrowing(
                    s, code,
                    "meta::Method.match_fn" + std::to_string(match_fn_arity) + " takes " +
                        std::to_string(match_fn_arity) + " type argument" +
                        (match_fn_arity == 1 ? "" : "s"),
                    st.m_Expr->m_Span);
                return false;
            }
            if (st.m_ConstFor->m_Bounds.empty()) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` over `m.match_fn*()` requires at least a return type "
                    "parameter `<R>`",
                    st.m_Span);
                return false;
            }
            std::vector<Type> resolved_prefixes;
            resolved_prefixes.reserve(static_cast<size_t>(match_fn_arity));
            if (st.m_Expr->m_TypeArgs) {
                for (const auto& ta : *st.m_Expr->m_TypeArgs) {
                    resolved_prefixes.push_back(ResolveLocalType(program, unit, scopes, ta.m_Type, ta.m_Span));
                    if (aborted()) {
                        return false;
                    }
                }
            }
            for (auto& p : st.m_ConstFor->m_Bounds) {
                p.m_Type = ScopedParameter(unit, st.m_Span, p.m_Name);
            }
            ResolveBounds(program, unit, st.m_ConstFor->m_Bounds, BoundSite::kLocal);
            if (aborted()) {
                return false;
            }
            std::vector<GenericParam> loop_params;
            if (const auto* active_params = ActiveTypeParameters(program)) {
                loop_params = *active_params;
            }
            for (const auto& p : st.m_ConstFor->m_Bounds) {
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
            for (size_t i = 0; i + 1 < st.m_ConstFor->m_Bounds.size(); ++i) {
                fn_params.push_back(st.m_ConstFor->m_Bounds[i].m_Type);
            }
            const Type fn_ret = st.m_ConstFor->m_Bounds.back().m_Type;
            const Type fn_type = Type::FunctionPointer(std::move(fn_params), fn_ret);
            st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::MethodSig;
            st.m_ConstFor->m_ParentVariantSymbol = found_var->id;
            st.m_ConstFor->m_TargetType = const_for_method_targets.at(found_var->id);
            st.m_ConstFor->m_PrefixTypes = std::move(resolved_prefixes);
            st.m_ConstFor->m_FieldType = fn_type;
            st.m_Expr->m_Type = Type{"void"};
            if (!st.m_Label.Empty()) {
                for (const auto& frame : loop_breaks) {
                    if (frame.label == st.m_Label) {
                        fail_nonthrowing(
                            s, "E0911",
                            "label '" + st.m_Label +
                                "' shadows the label of an enclosing loop",
                            st.m_Span);
                        return false;
                    }
                }
            }
            scopes.Push();
            st.m_Name = st.m_ConstFor->m_VarName;
            st.m_Type = fn_type;
            st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
            struct MultiParamCleanup {
                std::vector<const GenericParam*>& cf_params;
                size_t count = 0;
                ~MultiParamCleanup() {
                    while (count-- > 0) {
                        cf_params.pop_back();
                    }
                }
            } mp_cleanup{const_for_params, st.m_ConstFor->m_Bounds.size()};
            for (const auto& bp : st.m_ConstFor->m_Bounds) {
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
            loop_breaks.push_back({false, false, st.m_Label});
            statement(*st.m_Body);
            if (aborted()) {
                return false;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            loop_scope_guard.active = false;
            if (!st.m_Label.Empty() && !used) {
                fail_nonthrowing(
                    s, "E0912",
                    "label '" + st.m_Label +
                        "' is never used; remove it or name it in a 'break' / 'continue'",
                    st.m_Span);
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
            if (st.m_ConstFor->m_Bounds.size() > 1) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` takes at most one field-type parameter `<F: Bounds>`",
                    st.m_ConstFor->m_Bounds[1].m_Span);
                return false;
            }
            parent_variant_symbol = found_var->id;
            target = const_for_variant_enums.at(parent_variant_symbol);
            st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::VariantFields;
            st.m_ConstFor->m_ParentVariantSymbol = parent_variant_symbol;
        } else {
            if (!st.m_Expr || st.m_Expr->m_Kind != Expr::Kind::Call || !st.m_Expr->m_Args.empty() ||
                scopes.HasLocalRoot(st.m_Expr->m_Text)) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` iterable must be `meta::fields<T>()`, "
                    "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                    "`m.match_fn*()`",
                    st.m_Expr ? st.m_Expr->m_Span : st.m_Span);
                return false;
            }
            const auto selected = FindModuleMember(program, unit, st.m_Expr->m_Text);
            if (!selected ||
                program.BuiltinFamily(*selected->first, selected->second) !=
                    BuiltinFamily::Meta ||
                (selected->second != "fields" && selected->second != "variants" &&
                 selected->second != "methods")) {
                fail_nonthrowing(
                    s, "E0805",
                    "`const for` iterable must be `meta::fields<T>()`, "
                    "`meta::variants<E>()`, `v.fields()`, `meta::methods<T>()`, or "
                    "`m.match_fn*()`",
                    st.m_Expr->m_Span);
                return false;
            }
            is_variants = selected->second == "variants";
            is_methods = selected->second == "methods";
            if (is_variants) {
                if (!st.m_ConstFor->m_Bounds.empty()) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` over `meta::variants<E>()` takes no field-type "
                        "parameter",
                        st.m_ConstFor->m_Bounds[0].m_Span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.m_Expr, 1)) {
                    fail_nonthrowing(s, code, "meta::variants<E>() takes one type argument",
                                     st.m_Expr->m_Span);
                    return false;
                }
                target =
                    ResolveLocalType(program, unit, scopes, (*st.m_Expr->m_TypeArgs)[0].m_Type, (*st.m_Expr->m_TypeArgs)[0].m_Span);
                if (aborted()) {
                    return false;
                }
                if (!is_meta_enum(program, target) && !is_self_enum_ok(target)) {
                    fail_nonthrowing(s, "E0102",
                                     "type " + display_type(target) +
                                         " does not implement meta::Enum (expected an `enum`)",
                                     st.m_Expr->m_Span);
                    return false;
                }
                st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::Variants;
            } else if (is_methods) {
                if (!st.m_ConstFor->m_Bounds.empty()) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` over `meta::methods<T>()` takes no type parameter",
                        st.m_ConstFor->m_Bounds[0].m_Span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.m_Expr, 1)) {
                    fail_nonthrowing(s, code, "meta::methods<T>() takes one type argument",
                                     st.m_Expr->m_Span);
                    return false;
                }
                target =
                    ResolveLocalType(program, unit, scopes, (*st.m_Expr->m_TypeArgs)[0].m_Type, (*st.m_Expr->m_TypeArgs)[0].m_Span);
                if (aborted()) {
                    return false;
                }
                if (!is_meta_record(program, target) && !is_self_record_ok(target)) {
                    fail_nonthrowing(
                        s, "E0102",
                        "type " + display_type(target) +
                            " does not implement meta::Record (expected a `struct` or `c "
                            "struct`)",
                        st.m_Expr->m_Span);
                    return false;
                }
                st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::Methods;
            } else {
                if (st.m_ConstFor->m_Bounds.size() > 1) {
                    fail_nonthrowing(
                        s, "E0805",
                        "`const for` takes at most one field-type parameter `<F: Bounds>`",
                        st.m_ConstFor->m_Bounds[1].m_Span);
                    return false;
                }
                if (const auto* code = BuiltinArgumentError(*st.m_Expr, 1)) {
                    fail_nonthrowing(s, code, "meta::fields<T>() takes one type argument",
                                     st.m_Expr->m_Span);
                    return false;
                }
                target =
                    ResolveLocalType(program, unit, scopes, (*st.m_Expr->m_TypeArgs)[0].m_Type, (*st.m_Expr->m_TypeArgs)[0].m_Span);
                if (aborted()) {
                    return false;
                }
                if (!is_meta_record(program, target) && !is_self_record_ok(target)) {
                    fail_nonthrowing(
                        s, "E0102",
                        "type " + display_type(target) +
                            " does not implement meta::Record (expected a `struct` or `c "
                            "struct`)",
                        st.m_Expr->m_Span);
                    return false;
                }
                st.m_ConstFor->m_Kind = Stmt::ConstForInfo::Kind::Fields;
            }
        }
        st.m_ConstFor->m_TargetType = target;
        st.m_Expr->m_Type = Type{"void"};
        if (!st.m_Label.Empty()) {
            for (const auto& frame : loop_breaks) {
                if (frame.label == st.m_Label) {
                    fail_nonthrowing(
                        s, "E0911",
                        "label '" + st.m_Label + "' shadows the label of an enclosing loop",
                        st.m_Span);
                    return false;
                }
            }
        }
        if (is_methods) {
            const auto* method_template =
                RequireLangStruct(program, LangItem::Method, s, st.m_Span);
            if (aborted() || !method_template) {
                return false;
            }
            const Type meth_type =
                InstantiateType(program, method_template, nullptr, {target}, &unit, st.m_Span);
            if (aborted()) {
                return false;
            }
            st.m_ConstFor->m_FieldType = meth_type;
            scopes.Push();
            st.m_Name = st.m_ConstFor->m_VarName;
            st.m_Type = meth_type;
            st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
            const_for_symbols[st.m_Symbol] = ConstForHandle::Method;
            const_for_method_targets[st.m_Symbol] = target;
            struct MethodCleanup {
                std::unordered_map<int, ConstForHandle>& syms;
                std::unordered_map<int, Type>& targets;
                int sym;
                ~MethodCleanup() {
                    syms.erase(sym);
                    targets.erase(sym);
                }
            } meth_cleanup{const_for_symbols, const_for_method_targets, st.m_Symbol};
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
            loop_breaks.push_back({false, false, st.m_Label});
            statement(*st.m_Body);
            if (aborted()) {
                return false;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            loop_scope_guard.active = false;
            if (!st.m_Label.Empty() && !used) {
                fail_nonthrowing(
                    s, "E0912",
                    "label '" + st.m_Label +
                        "' is never used; remove it or name it in a 'break' / 'continue'",
                    st.m_Span);
                scopes.Pop();
                return false;
            }
            scopes.Pop();
            return false;
        }
        if (is_variants) {
            const auto* variant_template =
                RequireLangStruct(program, LangItem::Variant, s, st.m_Span);
            if (aborted() || !variant_template) {
                return false;
            }
            const Type var_type =
                InstantiateType(program, variant_template, nullptr, {target}, &unit, st.m_Span);
            if (aborted()) {
                return false;
            }
            st.m_ConstFor->m_FieldType = var_type;
            scopes.Push();
            st.m_Name = st.m_ConstFor->m_VarName;
            st.m_Type = var_type;
            st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
            const_for_symbols[st.m_Symbol] = ConstForHandle::Variant;
            const_for_variant_enums[st.m_Symbol] = target;
            struct VariantCleanup {
                std::unordered_map<int, ConstForHandle>& syms;
                std::unordered_map<int, Type>& enums;
                int sym;
                ~VariantCleanup() {
                    syms.erase(sym);
                    enums.erase(sym);
                }
            } var_cleanup{const_for_symbols, const_for_variant_enums, st.m_Symbol};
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
            loop_breaks.push_back({false, false, st.m_Label});
            statement(*st.m_Body);
            if (aborted()) {
                return false;
            }
            const bool used = loop_breaks.back().label_used;
            loop_breaks.pop_back();
            loop_scope_guard.active = false;
            if (!st.m_Label.Empty() && !used) {
                fail_nonthrowing(
                    s, "E0912",
                    "label '" + st.m_Label +
                        "' is never used; remove it or name it in a 'break' / 'continue'",
                    st.m_Span);
                scopes.Pop();
                return false;
            }
            scopes.Pop();
            return false;
        }
        if (!st.m_ConstFor->m_Bounds.empty()) {
            for (auto& p : st.m_ConstFor->m_Bounds) {
                p.m_Type = ScopedParameter(unit, st.m_Span, p.m_Name);
            }
            ResolveBounds(program, unit, st.m_ConstFor->m_Bounds, BoundSite::kLocal);
            if (aborted()) {
                return false;
            }
        }
        GenericParam field_param;
        if (!st.m_ConstFor->m_Bounds.empty()) {
            field_param = st.m_ConstFor->m_Bounds[0];
        } else {
            const int field_id = symbols_.FreshId(st.m_Span);
            if (aborted() || field_id < 0) {
                return false;
            }
            field_param.m_Name = "$field$" + std::to_string(field_id);
            field_param.m_Span = st.m_Span;
            field_param.m_Ref = true;
            field_param.m_Linear = true;
            field_param.m_LinearBound = true;
            field_param.m_Type = ScopedParameter(unit, st.m_Span, field_param.m_Name);
            auto traits = std::make_shared<TypeTraits>();
            traits->m_Copyable = false;
            traits->m_Borrows = true;
            traits->m_MutableBorrows = true;
            traits->m_Share = false;
            traits->m_Transfer = false;
            traits->m_ReloadSafe = false;
            traits->m_Plain = false;
            traits->m_ZeroValid = false;
            field_param.m_Type.m_Traits = std::move(traits);
        }
        st.m_ConstFor->m_ParamName = field_param.m_Name;
        if (!st.m_ConstFor->m_Bounds.empty()) {
            if (!TypeMentionsParameter(target)) {
                if (is_variant_fields) {
                    const auto found = program.m_Enumerations->find(target.m_Name);
                    if (found != program.m_Enumerations->end()) {
                        for (const auto& variant : found->second->m_Variants) {
                            if (variant.m_Inactive) {
                                continue;
                            }
                            for (const auto& field : variant.m_Fields) {
                                if (const auto why = const_for_bound_miss(
                                        program, st.m_ConstFor->m_Bounds[0], field.m_Type);
                                    !why.empty()) {
                                    fail_nonthrowing(
                                        s, "E0806",
                                        "variant '" + variant.m_Name + "' field '" + field.m_Name +
                                            "' of " + display_type(target) +
                                            " does not satisfy `const for` bound '" +
                                            st.m_ConstFor->m_Bounds[0].m_Name + "': " + why,
                                        st.m_Span);
                                    return false;
                                }
                            }
                        }
                    }
                } else {
                    const auto found = program.m_Structures->find(target.m_Name);
                    if (found != program.m_Structures->end()) {
                        for (const auto& field : found->second->m_Fields) {
                            if (!meta_field_visible(*found->second, field, module.m_Name)) {
                                continue;
                            }
                            if (const auto why = const_for_bound_miss(
                                    program, st.m_ConstFor->m_Bounds[0], field.m_Type);
                                !why.empty()) {
                                fail_nonthrowing(
                                    s, "E0806",
                                    "field '" + field.m_Name + "' of " + display_type(target) +
                                        " does not satisfy `const for` bound '" +
                                        st.m_ConstFor->m_Bounds[0].m_Name + "': " + why,
                                    st.m_Span);
                                return false;
                            }
                        }
                    }
                }
            } else if (current_function) {
                fn_const_for_reqs.push_back({current_function, target, st.m_ConstFor->m_Bounds[0],
                                             st.m_Span, module.m_Name, is_variant_fields});
            }
        }
        const auto* field_template = RequireLangStruct(program, LangItem::Field, s, st.m_Span);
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
                                              {target, field_param.m_Type}, &unit, st.m_Span);
        if (aborted()) {
            return false;
        }
        st.m_ConstFor->m_FieldType = field_type;
        scopes.Push();
        st.m_Name = st.m_ConstFor->m_VarName;
        st.m_Type = field_type;
        st.m_Symbol = symbols_.Bind(st.m_Name, st.m_Type, false, st.m_ConstFor->m_VarSpan);
        const_for_symbols[st.m_Symbol] =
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
        } sym_cleanup{const_for_symbols, st.m_Symbol, const_for_params, false};
        if (!st.m_ConstFor->m_Bounds.empty()) {
            const_for_params.push_back(&st.m_ConstFor->m_Bounds[0]);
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
        loop_breaks.push_back({false, false, st.m_Label});
        statement(*st.m_Body);
        if (aborted()) {
            return false;
        }
        const bool used = loop_breaks.back().label_used;
        loop_breaks.pop_back();
        loop_scope_guard.active = false;
        if (!st.m_Label.Empty() && !used) {
            fail_nonthrowing(
                s, "E0912",
                "label '" + st.m_Label +
                    "' is never used; remove it or name it in a 'break' / 'continue'",
                st.m_Span);
            scopes.Pop();
            return false;
        }
        scopes.Pop();
        return false;
    }
    case Stmt::Kind::Break:
    case Stmt::Kind::Continue:
        if (loop_breaks.empty()) {
            fail_nonthrowing(s, "E0105", "break/continue requires an enclosing loop", st.m_Span);
            return false;
        }
        if (st.m_Label.Empty()) {
            if (defer_depth > 0 && loop_breaks.size() <= defer_loop_floor) {
                fail_nonthrowing(s, "E0106", "break/continue cannot leave a `defer`", st.m_Span);
                return false;
            }
            st.m_LoopDepth = -1;
            if (st.m_Kind == Stmt::Kind::Break) {
                loop_breaks.back().broke = true;
            }
            break;
        }
        {
            size_t target = loop_breaks.size();
            while (target > 0 && loop_breaks[target - 1].label != st.m_Label) {
                --target;
            }
            if (target == 0) {
                fail_nonthrowing(s, "E0910", "no enclosing loop is labeled '" + st.m_Label + "'",
                                 st.m_Span);
                return false;
            }
            if (defer_depth > 0 && target - 1 < defer_loop_floor) {
                fail_nonthrowing(s, "E0106", "break/continue cannot leave a `defer`", st.m_Span);
                return false;
            }
            auto& frame = loop_breaks[target - 1];
            frame.label_used = true;
            if (st.m_Kind == Stmt::Kind::Break) {
                frame.broke = true;
            }
            st.m_LoopDepth = static_cast<int>(target - 1);
        }
        break;
    }
    return false;
}

}  // namespace Agni
