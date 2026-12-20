// Methods of Linter, run as part of its checked statement/expression walk.
// Never build a new frontend or reparse a proposed replacement here.
bool enabled(Idiom rule) const {
    return rules.policy.settings[static_cast<size_t>(rule)].level != LintLevel::Off;
}
bool comment_in(Span span) const {
    const auto it = std::lower_bound(index.comments.begin(), index.comments.end(), span.m_Start,
                                     [](Span c, size_t pos) { return c.m_End <= pos; });
    return it != index.comments.end() && it->m_Start < span.m_End;
}
void suggest(Idiom id, Span span, Span site, std::string message,
             std::optional<std::string> edit = {}, Span related = {}) {
    if (span.m_Start >= span.m_End || span.m_End > source.m_Text.size() || is_inactive(span)) {
        return;
    }
    const auto& rule = idiom_rule(id);
    const auto level = rules.policy.settings[static_cast<size_t>(id)].level;
    if (level == LintLevel::Off) {
        return;
    }
    Diagnostic d;
    d.m_Span = span;
    d.m_Message = std::move(message);
    if (edit && !comment_in(span)) {
        d.m_Fix = std::move(edit);
    }
    if (related.m_Start < related.m_End) {
        d.m_Related.emplace_back(source.Locate(related), "related branch or operation");
    }
    d.m_Facts.emplace(rule.kind, rule.name, "lint");
    rules.report(std::move(d), rule, level, site, current_fn_span);
}
static bool simple_value(const Expr& e) {
    if (e.kind == Expr::Name) {
        return e.symbol >= 0;
    }
    return e.kind == Expr::Boolean || e.kind == Expr::Integer;
}
static bool plain_condition(const Expr& e) {
    if (!(e.type == Type{"bool"})) {
        return false;
    }
    if (e.kind == Expr::Name) {
        return e.symbol >= 0;
    }
    if (e.kind != Expr::Binary || e.args.size() != 2 || !e.link_name.Empty()) {
        return false;
    }
    const auto& a = *e.args[0];
    const auto& b = *e.args[1];
    return simple_value(a) && simple_value(b) && (a.type.integer() || a.type == Type{"bool"}) &&
           a.type == b.type;
}
static const Stmt* sole(const Stmt* block) {
    if (!block || block->kind != Stmt::Block || block->unsafe_block || block->for_in ||
        block->range_for || block->statements.size() != 1) {
        return nullptr;
    }
    return block->statements.front().get();
}
static const Expr* returned(const Stmt* s) {
    return s && s->kind == Stmt::Return ? s->expr.get() : nullptr;
}
static bool same_exit(const Stmt* a, const Stmt* b) {
    if (!a || !b || a->kind != Stmt::Return || b->kind != Stmt::Return) {
        return false;
    }
    if (!a->expr || !b->expr) {
        return !a->expr && !b->expr;
    }
    const auto& l = *a->expr;
    const auto& r = *b->expr;
    return l.type == r.type && (l.type.integer() || l.type == Type{"bool"}) && simple_value(l) &&
           l.kind == r.kind && l.symbol == r.symbol && l.text == r.text;
}
// Require an imported, shipped method declaration on the checked receiver.
// Cache absence too. A lookup is needed only after a candidate has matched.
bool visible_method(std::string_view method, std::optional<const Function*>& cached) {
    if (!cached) {
        const auto lookup = [&](const Unit& owner) -> const Function* {
            if (!owner.shipped_std ||
                std::ranges::find(rules.unused_modules, &owner) != rules.unused_modules.end()) {
                return nullptr;
            }
            for (const auto& f : owner.module.functions) {
                if (f.name == method && f.public_symbol && f.receiver && !f.poisoned &&
                    !f.partial_body && !f.instance && !f.placeholder) {
                    return &f;
                }
            }
            return nullptr;
        };
        cached = lookup(unit);
        for (const auto& [alias, target] : unit.imports) {
            if (*cached) {
                break;
            }
            if (target < program.units.size()) {
                cached = lookup(*program.units[target]);
            }
        }
    }
    return *cached && *cached != enclosing;
}
void length_test(const Expr& e, Span site) {
    if (e.kind != Expr::Binary || !enabled(Idiom::len_zero) || e.args.size() != 2 ||
        !e.link_name.Empty() || !(e.type == Type{"bool"})) {
        return;
    }
    const bool reversed = e.args[0]->kind == Expr::Integer;
    const auto& zero = *e.args[reversed ? 0 : 1];
    const auto& len = *e.args[reversed ? 1 : 0];
    if (zero.kind != Expr::Integer || zero.literal != Expr::Literal::Number || !zero.constant ||
        *zero.constant != Wide{0} || len.kind != Expr::Length || len.args.size() != 1 ||
        !(len.type == Type{"usize"})) {
        return;
    }
    const bool negate = e.text == "!=" || e.text == (reversed ? "<" : ">");
    if (!negate && e.text != "==") {
        return;
    }
    const Expr* base = len.args[0].get();
    if (base->kind == Expr::Dereference && base->args.size() == 1) {
        base = base->args[0].get();
    }
    if (base->kind != Expr::Name || base->symbol < 0 || !base->type.slice() ||
        base->type.contains_mutable_borrow() || !base->type.element ||
        !base->type.element->element || base->type.element->element->contains_borrow() ||
        !visible_method("Slice.is_empty", slice_empty)) {
        return;
    }
    // The normalized receiver can inherit the entire call's span. The checked name
    // identifies the local. Offer an edit only when the source mapping is exact.
    const std::string replacement = (negate ? "!" : "") + base->text + ".is_empty()";
    const bool exact = text_of(source, len.span) == base->text + ".len()" && !e.parenthesized &&
                       !len.parenthesized;
    suggest(Idiom::len_zero, e.span, site, "test the slice directly with " + replacement,
            exact ? std::optional<std::string>(replacement) : std::nullopt);
}
void guards(const Stmt& st, const Stmt* next) {
    if (!enclosing || !st.condition || !st.body || is_inactive(st.span) ||
        condition_gated_block(source, *st.body)) {
        return;
    }
    const auto& cond = *st.condition;
    const auto* first = sole(st.body.get());
    const auto* yes = returned(first);
    const auto* alternate = st.otherwise ? sole(st.otherwise.get()) : next;
    const auto* no = returned(alternate);
    if (st.kind == Stmt::IfLet) {
        if (enabled(Idiom::manual_null_default) && yes && no && cond.kind == Expr::Name &&
            cond.symbol >= 0 && yes->kind == Expr::Name && yes->symbol == st.symbol &&
            st.symbol >= 0 && yes->type == no->type && yes->type == enclosing->result &&
            (yes->type.integer() || yes->type == Type{"bool"}) && !st.mutable_binding) {
            suggest(Idiom::manual_null_default, st.span, st.span,
                    "return the optional with ?? to evaluate the fallback only on absence", {},
                    no->span);
        }
        return;
    }
    if (st.kind != Stmt::If || !plain_condition(cond)) {
        return;
    }
    if (enabled(Idiom::needless_bool_return) && yes && no && yes->kind == Expr::Boolean &&
        no->kind == Expr::Boolean && yes->text != no->text && enclosing->result == Type{"bool"} &&
        yes->type == enclosing->result && no->type == enclosing->result) {
        const Span whole{st.span.m_Start, st.otherwise ? st.span.m_End : alternate->span.m_End};
        const auto operand = text_of(source, cond.span);
        const auto original = text_of(source, whole);
        std::optional<std::string> edit;
        if (!operand.empty() && original.starts_with("if") &&
            original.ends_with(st.otherwise ? "}" : ";") && !comment_in(whole)) {
            std::string value(operand);
            if (yes->text == "false") {
                value = "!(" + value + ")";
            }
            edit = "return " + value + ";";
        }
        suggest(Idiom::needless_bool_return, whole, st.span,
                yes->text == "false" ? "return the negated condition directly"
                                     : "return the boolean condition directly",
                std::move(edit), no->span);
        return;
    }
    if (!st.otherwise) {
        if (enabled(Idiom::collapsible_if) && first && first->kind == Stmt::If &&
            !first->otherwise && first->condition && plain_condition(*first->condition)) {
            suggest(Idiom::collapsible_if, st.span, st.span,
                    "combine these conditions in order with &&", {}, first->condition->span);
        }
        if (enabled(Idiom::duplicate_guard_body) && next && next->kind == Stmt::If &&
            !next->otherwise && next->condition && plain_condition(*next->condition) &&
            same_exit(first, sole(next->body.get()))) {
            suggest(Idiom::duplicate_guard_body, st.span, st.span,
                    "combine these guards in order with || to share their return", {}, next->span);
        }
        return;
    }
    if (enabled(Idiom::branch_assignment) && first && alternate && first->kind == Stmt::Assign &&
        alternate->kind == Stmt::Assign && first->op == "=" && alternate->op == "=" &&
        first->place && alternate->place && first->place->kind == Expr::Name &&
        alternate->place->kind == Expr::Name && first->place->symbol >= 0 &&
        first->place->symbol == alternate->place->symbol && first->expr && alternate->expr &&
        first->expr->type == alternate->expr->type && first->place->type == first->expr->type &&
        (first->expr->type.integer() || first->expr->type == Type{"bool"}) &&
        simple_value(*first->expr) && simple_value(*alternate->expr)) {
        suggest(Idiom::branch_assignment, st.span, st.span,
                "assign this local once from an if expression", {}, alternate->span);
    }
    if (enabled(Idiom::else_after_exit) && first && alternate &&
        stmt_terminates(source, *st.body) && first->kind == Stmt::Return &&
        alternate->kind == Stmt::Return && !condition_gated_block(source, *st.otherwise)) {
        suggest(Idiom::else_after_exit, st.otherwise->span, st.span,
                "the first branch returns. Move the final return after the if", {}, first->span);
    }
}

static bool scalar_value(const Type& type) {
    return type.integer() || type == Type{"bool"};
}
static const Expr* result_arg(const Expr* e, std::string_view name) {
    if (!e || e->kind != Expr::Variant || !e->result_constructor || e->text != name ||
        e->args.size() != 1) {
        return nullptr;
    }
    return e->args[0].get();
}
static bool bound_value(const Expr* e, int symbol) {
    return e && e->kind == Expr::Name && symbol >= 0 && e->symbol == symbol;
}
static bool plain_arm(const MatchArm& arm) {
    return !arm.wildcard && !arm.guard && arm.alternatives.empty() && !arm.or_group &&
           arm.target_conditions.empty() && arm.field_tests.empty();
}
bool forwards_error(const Expr& e, const Type& inner, int symbol) const {
    if (!enclosing->result.error || !(e.type == *enclosing->result.error)) {
        return false;
    }
    if (inner == e.type) {
        return bound_value(&e, symbol);
    }
    if (e.kind != Expr::Variant || e.symbol < 0 || e.args.size() != 1 ||
        !bound_value(e.args[0].get(), symbol)) {
        return false;
    }
    const auto it = program.enumerations->find(e.type.name.str());
    if (it == program.enumerations->end()) {
        return false;
    }
    const auto& variants = it->second->variants;
    const auto v = static_cast<size_t>(e.symbol);
    return v < variants.size() && variants[v].wraps && variants[v].fields.size() == 1 &&
           variants[v].fields[0].type == inner;
}
void result_match(const Expr& e, Span statement) {
    if (!enclosing || e.kind != Expr::Match || e.args.size() != 1 || e.arms.size() != 2 ||
        !plain_arm(*e.arms[0]) || !plain_arm(*e.arms[1])) {
        return;
    }
    const auto& input = e.args.front()->type;
    if (input.form != Type::Result || !input.error || !input.element ||
        !scalar_value(*input.element) || input.error->contains_borrow() ||
        input.error->needs_cleanup() || !input.error->copyable()) {
        return;
    }
    const auto& ok = *e.arms[e.arms[0]->variant == ".ok" ? 0 : 1];
    const auto& err = *e.arms[e.arms[0]->variant == ".err" ? 0 : 1];
    if (ok.variant != ".ok" || err.variant != ".err" || ok.symbols.size() != 1 ||
        err.symbols.size() != 1 || !ok.positional || !err.positional) {
        return;
    }
    const auto* failure = returned(sole(err.body.get()));
    if (!failure) {
        return;
    }
    const auto* payload = result_arg(failure, ".err");
    if (enabled(Idiom::manual_try) && payload && ok.expr &&
        bound_value(ok.expr.get(), ok.symbols.front()) && e.type == *input.element &&
        ok.expr->type == e.type && forwards_error(*payload, *input.error, err.symbols.front())) {
        suggest(Idiom::manual_try, e.span, statement,
                "use try on the input to propagate this error and bind its successful value", {},
                err.span);
        return;
    }
    if (enabled(Idiom::nested_success_path) && e.statement_match && ok.body &&
        ok.symbols.front() >= 0 && ok.body->kind == Stmt::Block &&
        ok.body->statements.size() == 2 && !ok.body->unsafe_block &&
        !condition_gated_block(source, *ok.body) && !condition_gated_block(source, *err.body)) {
        const auto& first = *ok.body->statements[0];
        const auto& last = *ok.body->statements[1];
        if (first.kind == Stmt::Binding && scalar_value(first.type) && !first.async_let &&
            !first.destructure_part && last.kind == Stmt::Return && last.expr &&
            !last.expr->type.contains_borrow()) {
            suggest(Idiom::nested_success_path, ok.span, statement,
                    "bind the successful payload with a small match, keep the early error return, "
                    "then continue",
                    {}, err.span);
        }
    }
}
void nested_pattern(const Expr& e, Span statement) {
    if (!enabled(Idiom::collapsible_match) || e.kind != Expr::Match || e.args.size() != 1 ||
        e.arms.size() < 2 || !scalar_value(e.type) || !e.args.front()->type.copyable() ||
        e.args.front()->type.contains_borrow() || e.args.front()->type.needs_cleanup()) {
        return;
    }
    for (const auto& arm : e.arms) {
        if (!plain_arm(*arm)) {
            return;
        }
    }
    for (const auto& arm : e.arms) {
        if (arm->symbols.size() != 1 || !arm->expr || arm->expr->kind != Expr::Match ||
            arm->fields.size() != 1) {
            continue;
        }
        const auto& inner = *arm->expr;
        if (inner.args.size() != 1 ||
            !bound_value(inner.args.front().get(), arm->symbols.front()) ||
            !inner.args.front()->type.copyable() || inner.arms.size() < 2 ||
            inner.args.front()->type.contains_borrow() ||
            !std::ranges::all_of(inner.arms, [](const auto& a) {
                return a && plain_arm(*a) && a->symbols.empty() && !a->variant.empty() &&
                       a->values.empty() && a->expr && simple_value(*a->expr);
            })) {
            continue;
        }
        suggest(Idiom::collapsible_match, inner.span, statement,
                "match these exhaustive variants directly inside the outer payload pattern", {},
                arm->span);
    }
}
void forward_result(const Stmt& st, const Stmt* next) {
    if (!enabled(Idiom::redundant_result_rewrap) || !enclosing ||
        enclosing->result.form != Type::Result || !enclosing->result.element ||
        !scalar_value(*enclosing->result.element) || enclosing->result.contains_borrow() ||
        enclosing->result.needs_cleanup()) {
        return;
    }
    const auto* step = result_arg(returned(&st), ".ok");
    if (st.kind == Stmt::Binding && st.expr && !st.mutable_binding && !st.async_let &&
        bound_value(result_arg(returned(next), ".ok"), st.symbol)) {
        step = st.expr.get();
    }
    if (!step || step->kind != Expr::Try || step->args.size() != 1 ||
        step->type != *enclosing->result.element || step->args[0]->type != enclosing->result ||
        step->args[0]->kind != Expr::Call) {
        return;
    }
    suggest(Idiom::redundant_result_rewrap, st.span, st.span,
            "return the identical result directly instead of reconstructing ok", {},
            step->args[0]->span);
}
void optional_result(const Stmt& st, const Stmt* next) {
    if (!enabled(Idiom::manual_ok_or) || st.kind != Stmt::IfLet || !st.condition ||
        st.condition->kind != Expr::Name || st.condition->symbol < 0 || st.mutable_binding ||
        !enclosing || enclosing->result.form != Type::Result ||
        !visible_method("Option.ok_or", option_ok_or)) {
        return;
    }
    const auto* success = result_arg(returned(sole(st.body.get())), ".ok");
    const auto* failure =
        result_arg(returned(st.otherwise ? sole(st.otherwise.get()) : next), ".err");
    if (!bound_value(success, st.symbol) || !scalar_value(success->type) ||
        !enclosing->result.element || success->type != *enclosing->result.element || !failure ||
        failure->kind != Expr::Variant || !failure->args.empty() || !failure->type.copyable() ||
        failure->type.needs_cleanup() || !enclosing->result.error ||
        failure->type != *enclosing->result.error || condition_gated_block(source, *st.body)) {
        return;
    }
    suggest(Idiom::manual_ok_or, st.span, st.span,
            "convert this optional with ok_or and the same constant error", {}, failure->span);
}
static const Expr* addend(const Stmt* st) {
    if (!st || st->kind != Stmt::Assign || st->op != "+=" || !st->place ||
        st->place->kind != Expr::Name || st->place->symbol < 0 || !st->place->type.integer() ||
        !st->expr || st->expr->kind != Expr::Binary || st->expr->text != "+" ||
        !st->expr->link_name.Empty() || st->expr->args.size() != 2 ||
        st->expr->args.front()->kind != Expr::PlaceValue) {
        return nullptr;
    }
    return st->expr->args.back().get();
}
static bool literal_number(const Expr* e, int n) {
    return e && e->kind == Expr::Integer && e->literal == Expr::Literal::Number && e->constant &&
           *e->constant == Wide(n);
}
static bool unit_step(const Stmt* st, int symbol) {
    return literal_number(addend(st), 1) && bound_value(st->place.get(), symbol);
}
static const Expr* underlying_slice(const Expr& receiver) {
    const Expr* x = &receiver;
    if (x->kind == Expr::Dereference && x->args.size() == 1) {
        x = x->args.front().get();
    }
    return x->kind == Expr::Name && x->symbol >= 0 && x->type.slice() &&
                   !x->type.contains_mutable_borrow()
               ? x
               : nullptr;
}
// The range form is already lowered to two temporaries and a counting loop.
// Accept only a single scalar accumulation. Its body cannot invalidate the loan.
bool manual_index(const Stmt& st) {
    if (!enabled(Idiom::manual_index_loop) || !enclosing || is_inactive(st.span)) {
        return false;
    }
    const Stmt* loop = &st;
    const Stmt* init = st.init.get();
    const Stmt* action = sole(st.body.get());
    const Expr* length = nullptr;
    int induction = -1;
    if (st.range_for && st.kind == Stmt::Block && st.statements.size() == 3) {
        const auto& end = *st.statements[0];
        init = st.statements[1].get();
        loop = st.statements[2].get();
        if (end.kind != Stmt::Binding || !loop->body || loop->body->statements.size() != 2 ||
            !loop->condition || loop->condition->args.size() != 2 ||
            !bound_value(loop->condition->args[1].get(), end.symbol)) {
            return false;
        }
        const auto& visible = *loop->body->statements.front();
        if (visible.kind != Stmt::Binding || !bound_value(visible.expr.get(), init->symbol)) {
            return false;
        }
        induction = visible.symbol;
        length = end.expr.get();
        action = sole(loop->body->statements.back().get());
    } else if (st.kind == Stmt::For && init && st.condition && st.condition->args.size() == 2) {
        induction = init->symbol;
        length = st.condition->args[1].get();
    }
    const auto* selection = addend(action);
    if (!selection || selection->kind != Expr::Index || selection->args.size() != 2 ||
        !bound_value(selection->args[1].get(), induction) || !selection->type.integer() ||
        !length || length->kind != Expr::Length || length->args.size() != 1 || !init ||
        init->kind != Stmt::Binding || !literal_number(init->expr.get(), 0) ||
        init->type != Type{"usize"} || loop->kind != Stmt::For || !loop->condition ||
        loop->condition->kind != Expr::Binary || loop->condition->text != "<" ||
        !bound_value(loop->condition->args.front().get(), init->symbol) ||
        !unit_step(loop->increment.get(), init->symbol) || action->place->symbol == induction ||
        !loop->body || condition_gated_block(source, *loop->body)) {
        return false;
    }
    const auto* xs = underlying_slice(*length->args[0]);
    if (!xs || !bound_value(underlying_slice(*selection->args[0]), xs->symbol)) {
        return false;
    }
    suggest(
        Idiom::manual_index_loop, st.span, st.span,
        "iterate directly over the slice and dereference each element. The index is only used here",
        {}, selection->span);
    return true;
}
void while_range(const Stmt& counter, const Stmt& loop) {
    if (!enabled(Idiom::manual_while_range) || !counter.mutable_binding || counter.symbol < 0 ||
        !literal_number(counter.expr.get(), 0) || counter.type != Type{"usize"} ||
        !loop.condition || loop.condition->kind != Expr::Binary || loop.condition->text != "<" ||
        loop.condition->args.size() != 2 ||
        !bound_value(loop.condition->args[0].get(), counter.symbol) || !loop.body ||
        loop.body->unsafe_block || loop.body->statements.size() != 2 ||
        condition_gated_block(source, *loop.body)) {
        return;
    }
    const auto& limit = *loop.condition->args[1];
    const auto& first = loop.body->statements.front();
    const auto& last = loop.body->statements.back();
    const auto use = used_symbols.lookup(counter.symbol);
    if (limit.kind != Expr::Name || limit.symbol < 0 || limit.type != counter.type ||
        limit.symbol == counter.symbol || !bound_value(addend(first.get()), counter.symbol) ||
        first->place->symbol == limit.symbol || first->place->symbol == counter.symbol ||
        !unit_step(last.get(), counter.symbol) || !use || use->last > loop.span.m_End ||
        used_in_inactive_block(counter.name.Str())) {
        return;
    }
    suggest(Idiom::manual_while_range, loop.span, counter.span,
            "use a half-open range from zero to the stable bound. The counter advances once per "
            "iteration",
            {}, counter.span);
}
bool standard_call(const Expr& call, std::string_view name) {
    const auto* target = targets.find(program, call);
    return target && target->owner->shipped_std && target->function->name == name;
}
void iterator_loop(const Stmt& st) {
    if (!enabled(Idiom::manual_iterator_loop) || !st.condition ||
        st.condition->kind != Expr::Boolean || st.condition->text != "true" || !st.body ||
        st.body->unsafe_block || st.body->statements.size() != 3 ||
        condition_gated_block(source, *st.body)) {
        return;
    }
    const auto& step = *st.body->statements[0];
    const auto& guard = *st.body->statements[1];
    const auto* exit = sole(guard.body.get());
    const auto* use = addend(st.body->statements[2].get());
    if (step.kind != Stmt::Binding || step.mutable_binding || !step.expr ||
        step.expr->args.size() != 1 || step.expr->args.front()->kind != Expr::Borrow ||
        guard.kind != Stmt::If || guard.otherwise || !guard.condition ||
        guard.condition->kind != Expr::OptionalTest || guard.condition->text != "==" ||
        guard.condition->args.size() != 1 ||
        !bound_value(guard.condition->args[0].get(), step.symbol) || !exit ||
        exit->kind != Stmt::Break) {
        return;
    }
    const auto& final = *st.body->statements[2];
    const auto& borrow = *step.expr->args.front();
    if (borrow.args.size() != 1 || borrow.args[0]->kind != Expr::Name ||
        borrow.args[0]->symbol < 0) {
        return;
    }
    if (final.kind == Stmt::IfLet && !final.mutable_binding && !final.otherwise &&
        bound_value(final.condition.get(), step.symbol)) {
        // The guarded binding can replace both tests only if the body neither advances
        // the iterator again nor retains a separate reference to the old optional.
        const auto last_in_loop = [&](int symbol, Span at) {
            auto it = used_symbols.lookup(symbol);
            return it && it->last <= at.m_End;
        };
        if (!last_in_loop(step.symbol, final.condition->span) ||
            !last_in_loop(borrow.args[0]->symbol, step.expr->span) ||
            !(standard_call(*step.expr, "Split.next") ||
              standard_call(*step.expr, "RangeIter.next"))) {
            return;
        }
    } else if (!use || use->kind != Expr::Binary || use->text != "??" || use->args.size() != 2 ||
               !bound_value(use->args[0].get(), step.symbol) ||
               !literal_number(use->args[1].get(), 0) ||
               !standard_call(*step.expr, "RangeIter.next")) {
        return;
    }
    suggest(Idiom::manual_iterator_loop, st.span, st.span,
            "use while let with the same next() call to borrow the iterator once per step", {},
            step.expr->span);
}
void reserve_new(const Stmt& st, const Stmt& next) {
    if (!enabled(Idiom::reserve_after_new) || !st.mutable_binding || !st.expr ||
        !st.expr->args.empty() || next.kind != Stmt::Expression || !next.expr ||
        next.expr->args.size() != 2) {
        return;
    }
    const auto& receiver = *next.expr->args[0];
    const auto& amount = *next.expr->args[1];
    const bool stable_length = amount.kind == Expr::Length && amount.args.size() == 1 &&
                               underlying_slice(*amount.args.front());
    if (receiver.kind != Expr::Borrow || receiver.args.size() != 1 ||
        !bound_value(receiver.args.front().get(), st.symbol) ||
        !(simple_value(amount) || stable_length) || amount.type != Type{"usize"} ||
        !standard_call(*st.expr, "ArrayList.new") ||
        !standard_call(*next.expr, "ArrayList.reserve")) {
        return;
    }
    suggest(Idiom::reserve_after_new, st.expr->span, st.span,
            "use ArrayList.with_capacity with the same initial reservation and default allocator",
            {}, next.expr->span);
}
// A wrapper that only fixes flags and forwards all of its own arguments
// already gives the operation a name at the calling boundary.
bool flag_wrapper(const Expr& call) const {
    const auto* single = sole(enclosing->body.get());
    if (!single || enclosing->parameters.empty() ||
        (single->kind != Stmt::Return && single->kind != Stmt::Expression) ||
        single->expr.get() != &call) {
        return false;
    }
    size_t param = 0;
    for (const auto& arg : call.args) {
        if (arg->kind == Expr::Boolean) {
            continue;
        }
        if (param == enclosing->parameters.size() ||
            !bound_value(arg.get(), enclosing->parameters[param].symbol)) {
            return false;
        }
        ++param;
    }
    return param == enclosing->parameters.size();
}
void boolean_runs(const Expr& call, Span statement) {
    if (!enabled(Idiom::adjacent_boolean_arguments) || !enclosing || enclosing->test ||
        enclosing->bench || enclosing->c_abi != Function::CAbi::None || call.args.size() < 2 ||
        enclosing->name.starts_with('$') || call.instance_call) {
        return;
    }
    const auto literal = [&](size_t i) {
        const auto& e = *call.args[i];
        return e.kind == Expr::Boolean && e.type == Type{"bool"} &&
               e.span.m_Start >= call.span.m_Start && e.span.m_End <= call.span.m_End &&
               e.span.m_Start < e.span.m_End && text_of(source, e.span) == e.text;
    };
    for (size_t i = 0; i < call.args.size();) {
        const size_t first = i++;
        if (!literal(first)) {
            continue;
        }
        while (i < call.args.size() && literal(i)) {
            ++i;
        }
        if (i - first < 2) {
            continue;
        }
        const auto* target = targets.find(program, call);
        if (!target || flag_wrapper(call)) {
            return;
        }
        const auto& f = *target->function;
        if (f.parameters.size() != call.args.size() || f.name.starts_with('$') ||
            !f.generics.empty() || f.test || f.bench) {
            return;
        }
        bool named = true;
        std::string flags;
        for (size_t j = first; j < i; ++j) {
            const auto& p = f.parameters[j];
            if (p.type != Type{"bool"} || p.name.empty() || p.name == "_" ||
                p.name.starts_with('$') ||
                (j > first && call.args[j - 1]->span.m_End > call.args[j]->span.m_Start)) {
                named = false;
                break;
            }
            if (j != first) {
                flags += ", ";
            }
            flags += p.name + " is " + call.args[j]->text;
        }
        if (!named) {
            continue;
        }
        suggest(Idiom::adjacent_boolean_arguments,
                {call.args[first]->span.m_Start, call.args[i - 1]->span.m_End}, statement,
                "consecutive boolean literals set these flags in " + f.name + ": " + flags +
                    ". Consider a named operation or an options type",
                {}, target->owner == &unit ? f.parameters[first].span : Span{});
    }
}
void idiom_statement(const Stmt& st, const Stmt* next) {
    if (st.range_for) {
        manual_index(st);
    }
    if (st.kind == Stmt::Binding && next) {
        if (next->kind == Stmt::While) {
            while_range(st, *next);
        }
        if (next->kind == Stmt::Expression) {
            reserve_new(st, *next);
        }
    }
    if (st.kind == Stmt::While) {
        iterator_loop(st);
    }
    if (st.kind == Stmt::Return || st.kind == Stmt::Binding) {
        forward_result(st, next);
    }
    if (st.kind == Stmt::IfLet) {
        optional_result(st, next);
    }
    if (st.kind == Stmt::If || st.kind == Stmt::IfLet) {
        guards(st, next);
    }
}
