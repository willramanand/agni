// Methods of Linter, run as part of its checked statement/expression walk.
// Never build a new frontend or reparse a proposed replacement here.
bool enabled(Idiom rule) const {
    return m_Rules.m_Policy.m_Settings[static_cast<size_t>(rule)].m_Level != LintLevel::Off;
}
bool comment_in(Span span) const {
    const auto it = std::lower_bound(m_Index.m_Comments.begin(), m_Index.m_Comments.end(), span.m_Start,
                                     [](Span c, size_t pos) { return c.m_End <= pos; });
    return it != m_Index.m_Comments.end() && it->m_Start < span.m_End;
}
void suggest(Idiom id, Span span, Span site, std::string message,
             std::optional<std::string> edit = {}, Span related = {}) {
    if (span.m_Start >= span.m_End || span.m_End > m_Source.m_Text.size() || IsInactive(span)) {
        return;
    }
    const auto& rule = IdiomRule(id);
    const auto level = m_Rules.m_Policy.m_Settings[static_cast<size_t>(id)].m_Level;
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
        d.m_Related.emplace_back(m_Source.Locate(related), "related branch or operation");
    }
    d.m_Facts.emplace(rule.m_Kind, rule.m_Name, "lint");
    m_Rules.Report(std::move(d), rule, level, site, m_CurrentFnSpan);
}
static bool simple_value(const Expr& e) {
    if (e.m_Kind == Expr::Kind::Name) {
        return e.m_Symbol >= 0;
    }
    return e.m_Kind == Expr::Kind::Boolean || e.m_Kind == Expr::Kind::Integer;
}
static bool plain_condition(const Expr& e) {
    if (!(e.m_Type == Type{"bool"})) {
        return false;
    }
    if (e.m_Kind == Expr::Kind::Name) {
        return e.m_Symbol >= 0;
    }
    if (e.m_Kind != Expr::Kind::Binary || e.m_Args.size() != 2 || !e.m_LinkName.Empty()) {
        return false;
    }
    const auto& a = *e.m_Args[0];
    const auto& b = *e.m_Args[1];
    return simple_value(a) && simple_value(b) && (a.m_Type.Integer() || a.m_Type == Type{"bool"}) &&
           a.m_Type == b.m_Type;
}
static const Stmt* sole(const Stmt* block) {
    if (!block || block->m_Kind != Stmt::Kind::Block || block->m_UnsafeBlock || block->m_ForIn ||
        block->m_RangeFor || block->m_Statements.size() != 1) {
        return nullptr;
    }
    return block->m_Statements.front().Get();
}
static const Expr* returned(const Stmt* s) {
    return s && s->m_Kind == Stmt::Kind::Return ? s->m_Expr.Get() : nullptr;
}
static bool same_exit(const Stmt* a, const Stmt* b) {
    if (!a || !b || a->m_Kind != Stmt::Kind::Return || b->m_Kind != Stmt::Kind::Return) {
        return false;
    }
    if (!a->m_Expr || !b->m_Expr) {
        return !a->m_Expr && !b->m_Expr;
    }
    const auto& l = *a->m_Expr;
    const auto& r = *b->m_Expr;
    return l.m_Type == r.m_Type && (l.m_Type.Integer() || l.m_Type == Type{"bool"}) && simple_value(l) &&
           l.m_Kind == r.m_Kind && l.m_Symbol == r.m_Symbol && l.m_Text == r.m_Text;
}
// Require an imported, shipped method declaration on the checked receiver.
// Cache absence too. A lookup is needed only after a candidate has matched.
bool visible_method(std::string_view method, std::optional<const Function*>& cached) {
    if (!cached) {
        const auto lookup = [&](const Unit& owner) -> const Function* {
            if (!owner.m_ShippedStd ||
                std::ranges::find(m_Rules.m_UnusedModules, &owner) != m_Rules.m_UnusedModules.end()) {
                return nullptr;
            }
            for (const auto& f : owner.m_Module.m_Functions) {
                if (f.m_Name == method && f.m_PublicSymbol && f.m_Receiver && !f.m_Poisoned &&
                    !f.m_PartialBody && !f.m_Instance && !f.m_Placeholder) {
                    return &f;
                }
            }
            return nullptr;
        };
        cached = lookup(m_Unit);
        for (const auto& [alias, target] : m_Unit.m_Imports) {
            if (*cached) {
                break;
            }
            if (target < m_Program.m_Units.size()) {
                cached = lookup(*m_Program.m_Units[target]);
            }
        }
    }
    return *cached && *cached != m_Enclosing;
}
void length_test(const Expr& e, Span site) {
    if (e.m_Kind != Expr::Kind::Binary || !enabled(Idiom::len_zero) || e.m_Args.size() != 2 ||
        !e.m_LinkName.Empty() || !(e.m_Type == Type{"bool"})) {
        return;
    }
    const bool reversed = e.m_Args[0]->m_Kind == Expr::Kind::Integer;
    const auto& zero = *e.m_Args[reversed ? 0 : 1];
    const auto& len = *e.m_Args[reversed ? 1 : 0];
    if (zero.m_Kind != Expr::Kind::Integer || zero.m_Literal != Expr::Literal::Number || !zero.m_Constant ||
        *zero.m_Constant != Wide{0} || len.m_Kind != Expr::Kind::Length || len.m_Args.size() != 1 ||
        !(len.m_Type == Type{"usize"})) {
        return;
    }
    const bool negate = e.m_Text == "!=" || e.m_Text == (reversed ? "<" : ">");
    if (!negate && e.m_Text != "==") {
        return;
    }
    const Expr* base = len.m_Args[0].Get();
    if (base->m_Kind == Expr::Kind::Dereference && base->m_Args.size() == 1) {
        base = base->m_Args[0].Get();
    }
    if (base->m_Kind != Expr::Kind::Name || base->m_Symbol < 0 || !base->m_Type.Slice() ||
        base->m_Type.ContainsMutableBorrow() || !base->m_Type.m_Element ||
        !base->m_Type.m_Element->m_Element || base->m_Type.m_Element->m_Element->ContainsBorrow() ||
        !visible_method("Slice.is_empty", m_SliceEmpty)) {
        return;
    }
    // The normalized receiver can inherit the entire call's span. The checked name
    // identifies the local. Offer an edit only when the source mapping is exact.
    const std::string replacement = (negate ? "!" : "") + base->m_Text + ".is_empty()";
    const bool exact = TextOf(m_Source, len.m_Span) == base->m_Text + ".len()" && !e.m_Parenthesized &&
                       !len.m_Parenthesized;
    suggest(Idiom::len_zero, e.m_Span, site, "test the slice directly with " + replacement,
            exact ? std::optional<std::string>(replacement) : std::nullopt);
}
void guards(const Stmt& st, const Stmt* next) {
    if (!m_Enclosing || !st.m_Condition || !st.m_Body || IsInactive(st.m_Span) ||
        ConditionGatedBlock(m_Source, *st.m_Body)) {
        return;
    }
    const auto& cond = *st.m_Condition;
    const auto* first = sole(st.m_Body.Get());
    const auto* yes = returned(first);
    const auto* alternate = st.m_Otherwise ? sole(st.m_Otherwise.Get()) : next;
    const auto* no = returned(alternate);
    if (st.m_Kind == Stmt::Kind::IfLet) {
        if (enabled(Idiom::manual_null_default) && yes && no && cond.m_Kind == Expr::Kind::Name &&
            cond.m_Symbol >= 0 && yes->m_Kind == Expr::Kind::Name && yes->m_Symbol == st.m_Symbol &&
            st.m_Symbol >= 0 && yes->m_Type == no->m_Type && yes->m_Type == m_Enclosing->m_Result &&
            (yes->m_Type.Integer() || yes->m_Type == Type{"bool"}) && !st.m_MutableBinding) {
            suggest(Idiom::manual_null_default, st.m_Span, st.m_Span,
                    "return the optional with ?? to evaluate the fallback only on absence", {},
                    no->m_Span);
        }
        return;
    }
    if (st.m_Kind != Stmt::Kind::If || !plain_condition(cond)) {
        return;
    }
    if (enabled(Idiom::needless_bool_return) && yes && no && yes->m_Kind == Expr::Kind::Boolean &&
        no->m_Kind == Expr::Kind::Boolean && yes->m_Text != no->m_Text && m_Enclosing->m_Result == Type{"bool"} &&
        yes->m_Type == m_Enclosing->m_Result && no->m_Type == m_Enclosing->m_Result) {
        const Span whole{st.m_Span.m_Start, st.m_Otherwise ? st.m_Span.m_End : alternate->m_Span.m_End};
        const auto operand = TextOf(m_Source, cond.m_Span);
        const auto original = TextOf(m_Source, whole);
        std::optional<std::string> edit;
        if (!operand.empty() && original.starts_with("if") &&
            original.ends_with(st.m_Otherwise ? "}" : ";") && !comment_in(whole)) {
            std::string value(operand);
            if (yes->m_Text == "false") {
                value = "!(" + value + ")";
            }
            edit = "return " + value + ";";
        }
        suggest(Idiom::needless_bool_return, whole, st.m_Span,
                yes->m_Text == "false" ? "return the negated condition directly"
                                     : "return the boolean condition directly",
                std::move(edit), no->m_Span);
        return;
    }
    if (!st.m_Otherwise) {
        if (enabled(Idiom::collapsible_if) && first && first->m_Kind == Stmt::Kind::If &&
            !first->m_Otherwise && first->m_Condition && plain_condition(*first->m_Condition)) {
            suggest(Idiom::collapsible_if, st.m_Span, st.m_Span,
                    "combine these conditions in order with &&", {}, first->m_Condition->m_Span);
        }
        if (enabled(Idiom::duplicate_guard_body) && next && next->m_Kind == Stmt::Kind::If &&
            !next->m_Otherwise && next->m_Condition && plain_condition(*next->m_Condition) &&
            same_exit(first, sole(next->m_Body.Get()))) {
            suggest(Idiom::duplicate_guard_body, st.m_Span, st.m_Span,
                    "combine these guards in order with || to share their return", {}, next->m_Span);
        }
        return;
    }
    if (enabled(Idiom::branch_assignment) && first && alternate && first->m_Kind == Stmt::Kind::Assign &&
        alternate->m_Kind == Stmt::Kind::Assign && first->m_Op == "=" && alternate->m_Op == "=" &&
        first->m_Place && alternate->m_Place && first->m_Place->m_Kind == Expr::Kind::Name &&
        alternate->m_Place->m_Kind == Expr::Kind::Name && first->m_Place->m_Symbol >= 0 &&
        first->m_Place->m_Symbol == alternate->m_Place->m_Symbol && first->m_Expr && alternate->m_Expr &&
        first->m_Expr->m_Type == alternate->m_Expr->m_Type && first->m_Place->m_Type == first->m_Expr->m_Type &&
        (first->m_Expr->m_Type.Integer() || first->m_Expr->m_Type == Type{"bool"}) &&
        simple_value(*first->m_Expr) && simple_value(*alternate->m_Expr)) {
        suggest(Idiom::branch_assignment, st.m_Span, st.m_Span,
                "assign this local once from an if expression", {}, alternate->m_Span);
    }
    if (enabled(Idiom::else_after_exit) && first && alternate &&
        StmtTerminates(m_Source, *st.m_Body) && first->m_Kind == Stmt::Kind::Return &&
        alternate->m_Kind == Stmt::Kind::Return && !ConditionGatedBlock(m_Source, *st.m_Otherwise)) {
        suggest(Idiom::else_after_exit, st.m_Otherwise->m_Span, st.m_Span,
                "the first branch returns. Move the final return after the if", {}, first->m_Span);
    }
}

static bool scalar_value(const Type& type) {
    return type.Integer() || type == Type{"bool"};
}
static const Expr* result_arg(const Expr* e, std::string_view name) {
    if (!e || e->m_Kind != Expr::Kind::Variant || !e->m_ResultConstructor || e->m_Text != name ||
        e->m_Args.size() != 1) {
        return nullptr;
    }
    return e->m_Args[0].Get();
}
static bool bound_value(const Expr* e, int symbol) {
    return e && e->m_Kind == Expr::Kind::Name && symbol >= 0 && e->m_Symbol == symbol;
}
static bool plain_arm(const MatchArm& arm) {
    return !arm.m_Wildcard && !arm.m_Guard && arm.m_Alternatives.empty() && !arm.m_OrGroup &&
           arm.m_TargetConditions.empty() && arm.m_FieldTests.empty();
}
bool forwards_error(const Expr& e, const Type& inner, int symbol) const {
    if (!m_Enclosing->m_Result.m_Error || !(e.m_Type == *m_Enclosing->m_Result.m_Error)) {
        return false;
    }
    if (inner == e.m_Type) {
        return bound_value(&e, symbol);
    }
    if (e.m_Kind != Expr::Kind::Variant || e.m_Symbol < 0 || e.m_Args.size() != 1 ||
        !bound_value(e.m_Args[0].Get(), symbol)) {
        return false;
    }
    const auto it = m_Program.m_Enumerations->find(e.m_Type.m_Name.Str());
    if (it == m_Program.m_Enumerations->end()) {
        return false;
    }
    const auto& variants = it->second->m_Variants;
    const auto v = static_cast<size_t>(e.m_Symbol);
    return v < variants.size() && variants[v].m_Wraps && variants[v].m_Fields.size() == 1 &&
           variants[v].m_Fields[0].m_Type == inner;
}
void result_match(const Expr& e, Span statement) {
    if (!m_Enclosing || e.m_Kind != Expr::Kind::Match || e.m_Args.size() != 1 || e.m_Arms.size() != 2 ||
        !plain_arm(*e.m_Arms[0]) || !plain_arm(*e.m_Arms[1])) {
        return;
    }
    const auto& input = e.m_Args.front()->m_Type;
    if (input.m_Form != Type::Form::Result || !input.m_Error || !input.m_Element ||
        !scalar_value(*input.m_Element) || input.m_Error->ContainsBorrow() ||
        input.m_Error->NeedsCleanup() || !input.m_Error->Copyable()) {
        return;
    }
    const auto& ok = *e.m_Arms[e.m_Arms[0]->m_Variant == ".ok" ? 0 : 1];
    const auto& err = *e.m_Arms[e.m_Arms[0]->m_Variant == ".err" ? 0 : 1];
    if (ok.m_Variant != ".ok" || err.m_Variant != ".err" || ok.m_Symbols.size() != 1 ||
        err.m_Symbols.size() != 1 || !ok.m_Positional || !err.m_Positional) {
        return;
    }
    const auto* failure = returned(sole(err.m_Body.Get()));
    if (!failure) {
        return;
    }
    const auto* payload = result_arg(failure, ".err");
    if (enabled(Idiom::manual_try) && payload && ok.m_Expr &&
        bound_value(ok.m_Expr.Get(), ok.m_Symbols.front()) && e.m_Type == *input.m_Element &&
        ok.m_Expr->m_Type == e.m_Type && forwards_error(*payload, *input.m_Error, err.m_Symbols.front())) {
        suggest(Idiom::manual_try, e.m_Span, statement,
                "use try on the input to propagate this error and bind its successful value", {},
                err.m_Span);
        return;
    }
    if (enabled(Idiom::nested_success_path) && e.m_StatementMatch && ok.m_Body &&
        ok.m_Symbols.front() >= 0 && ok.m_Body->m_Kind == Stmt::Kind::Block &&
        ok.m_Body->m_Statements.size() == 2 && !ok.m_Body->m_UnsafeBlock &&
        !ConditionGatedBlock(m_Source, *ok.m_Body) && !ConditionGatedBlock(m_Source, *err.m_Body)) {
        const auto& first = *ok.m_Body->m_Statements[0];
        const auto& last = *ok.m_Body->m_Statements[1];
        if (first.m_Kind == Stmt::Kind::Binding && scalar_value(first.m_Type) && !first.m_AsyncLet &&
            !first.m_DestructurePart && last.m_Kind == Stmt::Kind::Return && last.m_Expr &&
            !last.m_Expr->m_Type.ContainsBorrow()) {
            suggest(Idiom::nested_success_path, ok.m_Span, statement,
                    "bind the successful payload with a small match, keep the early error return, "
                    "then continue",
                    {}, err.m_Span);
        }
    }
}
void nested_pattern(const Expr& e, Span statement) {
    if (!enabled(Idiom::collapsible_match) || e.m_Kind != Expr::Kind::Match || e.m_Args.size() != 1 ||
        e.m_Arms.size() < 2 || !scalar_value(e.m_Type) || !e.m_Args.front()->m_Type.Copyable() ||
        e.m_Args.front()->m_Type.ContainsBorrow() || e.m_Args.front()->m_Type.NeedsCleanup()) {
        return;
    }
    for (const auto& arm : e.m_Arms) {
        if (!plain_arm(*arm)) {
            return;
        }
    }
    for (const auto& arm : e.m_Arms) {
        if (arm->m_Symbols.size() != 1 || !arm->m_Expr || arm->m_Expr->m_Kind != Expr::Kind::Match ||
            arm->m_Fields.size() != 1) {
            continue;
        }
        const auto& inner = *arm->m_Expr;
        if (inner.m_Args.size() != 1 ||
            !bound_value(inner.m_Args.front().Get(), arm->m_Symbols.front()) ||
            !inner.m_Args.front()->m_Type.Copyable() || inner.m_Arms.size() < 2 ||
            inner.m_Args.front()->m_Type.ContainsBorrow() ||
            !std::ranges::all_of(inner.m_Arms, [](const auto& a) {
                return a && plain_arm(*a) && a->m_Symbols.empty() && !a->m_Variant.empty() &&
                       a->m_Values.empty() && a->m_Expr && simple_value(*a->m_Expr);
            })) {
            continue;
        }
        suggest(Idiom::collapsible_match, inner.m_Span, statement,
                "match these exhaustive variants directly inside the outer payload pattern", {},
                arm->m_Span);
    }
}
void forward_result(const Stmt& st, const Stmt* next) {
    if (!enabled(Idiom::redundant_result_rewrap) || !m_Enclosing ||
        m_Enclosing->m_Result.m_Form != Type::Form::Result || !m_Enclosing->m_Result.m_Element ||
        !scalar_value(*m_Enclosing->m_Result.m_Element) || m_Enclosing->m_Result.ContainsBorrow() ||
        m_Enclosing->m_Result.NeedsCleanup()) {
        return;
    }
    const auto* step = result_arg(returned(&st), ".ok");
    if (st.m_Kind == Stmt::Kind::Binding && st.m_Expr && !st.m_MutableBinding && !st.m_AsyncLet &&
        bound_value(result_arg(returned(next), ".ok"), st.m_Symbol)) {
        step = st.m_Expr.Get();
    }
    if (!step || step->m_Kind != Expr::Kind::Try || step->m_Args.size() != 1 ||
        step->m_Type != *m_Enclosing->m_Result.m_Element || step->m_Args[0]->m_Type != m_Enclosing->m_Result ||
        step->m_Args[0]->m_Kind != Expr::Kind::Call) {
        return;
    }
    suggest(Idiom::redundant_result_rewrap, st.m_Span, st.m_Span,
            "return the identical result directly instead of reconstructing ok", {},
            step->m_Args[0]->m_Span);
}
void optional_result(const Stmt& st, const Stmt* next) {
    if (!enabled(Idiom::manual_ok_or) || st.m_Kind != Stmt::Kind::IfLet || !st.m_Condition ||
        st.m_Condition->m_Kind != Expr::Kind::Name || st.m_Condition->m_Symbol < 0 || st.m_MutableBinding ||
        !m_Enclosing || m_Enclosing->m_Result.m_Form != Type::Form::Result ||
        !visible_method("Option.ok_or", m_OptionOkOr)) {
        return;
    }
    const auto* success = result_arg(returned(sole(st.m_Body.Get())), ".ok");
    const auto* failure =
        result_arg(returned(st.m_Otherwise ? sole(st.m_Otherwise.Get()) : next), ".err");
    if (!bound_value(success, st.m_Symbol) || !scalar_value(success->m_Type) ||
        !m_Enclosing->m_Result.m_Element || success->m_Type != *m_Enclosing->m_Result.m_Element || !failure ||
        failure->m_Kind != Expr::Kind::Variant || !failure->m_Args.empty() || !failure->m_Type.Copyable() ||
        failure->m_Type.NeedsCleanup() || !m_Enclosing->m_Result.m_Error ||
        failure->m_Type != *m_Enclosing->m_Result.m_Error || ConditionGatedBlock(m_Source, *st.m_Body)) {
        return;
    }
    suggest(Idiom::manual_ok_or, st.m_Span, st.m_Span,
            "convert this optional with ok_or and the same constant error", {}, failure->m_Span);
}
static const Expr* addend(const Stmt* st) {
    if (!st || st->m_Kind != Stmt::Kind::Assign || st->m_Op != "+=" || !st->m_Place ||
        st->m_Place->m_Kind != Expr::Kind::Name || st->m_Place->m_Symbol < 0 || !st->m_Place->m_Type.Integer() ||
        !st->m_Expr || st->m_Expr->m_Kind != Expr::Kind::Binary || st->m_Expr->m_Text != "+" ||
        !st->m_Expr->m_LinkName.Empty() || st->m_Expr->m_Args.size() != 2 ||
        st->m_Expr->m_Args.front()->m_Kind != Expr::Kind::PlaceValue) {
        return nullptr;
    }
    return st->m_Expr->m_Args.back().Get();
}
static bool literal_number(const Expr* e, int n) {
    return e && e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Number && e->m_Constant &&
           *e->m_Constant == Wide(n);
}
static bool unit_step(const Stmt* st, int symbol) {
    return literal_number(addend(st), 1) && bound_value(st->m_Place.Get(), symbol);
}
static const Expr* underlying_slice(const Expr& receiver) {
    const Expr* x = &receiver;
    if (x->m_Kind == Expr::Kind::Dereference && x->m_Args.size() == 1) {
        x = x->m_Args.front().Get();
    }
    return x->m_Kind == Expr::Kind::Name && x->m_Symbol >= 0 && x->m_Type.Slice() &&
                   !x->m_Type.ContainsMutableBorrow()
               ? x
               : nullptr;
}
// The range form is already lowered to two temporaries and a counting loop.
// Accept only a single scalar accumulation. Its body cannot invalidate the loan.
bool manual_index(const Stmt& st) {
    if (!enabled(Idiom::manual_index_loop) || !m_Enclosing || IsInactive(st.m_Span)) {
        return false;
    }
    const struct Stmt* loop = &st;
    const struct Stmt* init = st.m_Init.Get();
    const struct Stmt* action = sole(st.m_Body.Get());
    const Expr* length = nullptr;
    int induction = -1;
    if (st.m_RangeFor && st.m_Kind == Stmt::Kind::Block && st.m_Statements.size() == 3) {
        const auto& end = *st.m_Statements[0];
        init = st.m_Statements[1].Get();
        loop = st.m_Statements[2].Get();
        if (end.m_Kind != Stmt::Kind::Binding || !loop->m_Body || loop->m_Body->m_Statements.size() != 2 ||
            !loop->m_Condition || loop->m_Condition->m_Args.size() != 2 ||
            !bound_value(loop->m_Condition->m_Args[1].Get(), end.m_Symbol)) {
            return false;
        }
        const auto& visible = *loop->m_Body->m_Statements.front();
        if (visible.m_Kind != Stmt::Kind::Binding || !bound_value(visible.m_Expr.Get(), init->m_Symbol)) {
            return false;
        }
        induction = visible.m_Symbol;
        length = end.m_Expr.Get();
        action = sole(loop->m_Body->m_Statements.back().Get());
    } else if (st.m_Kind == Stmt::Kind::For && init && st.m_Condition && st.m_Condition->m_Args.size() == 2) {
        induction = init->m_Symbol;
        length = st.m_Condition->m_Args[1].Get();
    }
    const auto* selection = addend(action);
    if (!selection || selection->m_Kind != Expr::Kind::Index || selection->m_Args.size() != 2 ||
        !bound_value(selection->m_Args[1].Get(), induction) || !selection->m_Type.Integer() ||
        !length || length->m_Kind != Expr::Kind::Length || length->m_Args.size() != 1 || !init ||
        init->m_Kind != Stmt::Kind::Binding || !literal_number(init->m_Expr.Get(), 0) ||
        init->m_Type != Type{"usize"} || loop->m_Kind != Stmt::Kind::For || !loop->m_Condition ||
        loop->m_Condition->m_Kind != Expr::Kind::Binary || loop->m_Condition->m_Text != "<" ||
        !bound_value(loop->m_Condition->m_Args.front().Get(), init->m_Symbol) ||
        !unit_step(loop->m_Increment.Get(), init->m_Symbol) || action->m_Place->m_Symbol == induction ||
        !loop->m_Body || ConditionGatedBlock(m_Source, *loop->m_Body)) {
        return false;
    }
    const auto* xs = underlying_slice(*length->m_Args[0]);
    if (!xs || !bound_value(underlying_slice(*selection->m_Args[0]), xs->m_Symbol)) {
        return false;
    }
    suggest(
        Idiom::manual_index_loop, st.m_Span, st.m_Span,
        "iterate directly over the slice and dereference each element. The index is only used here",
        {}, selection->m_Span);
    return true;
}
void while_range(const Stmt& counter, const Stmt& loop) {
    if (!enabled(Idiom::manual_while_range) || !counter.m_MutableBinding || counter.m_Symbol < 0 ||
        !literal_number(counter.m_Expr.Get(), 0) || counter.m_Type != Type{"usize"} ||
        !loop.m_Condition || loop.m_Condition->m_Kind != Expr::Kind::Binary || loop.m_Condition->m_Text != "<" ||
        loop.m_Condition->m_Args.size() != 2 ||
        !bound_value(loop.m_Condition->m_Args[0].Get(), counter.m_Symbol) || !loop.m_Body ||
        loop.m_Body->m_UnsafeBlock || loop.m_Body->m_Statements.size() != 2 ||
        ConditionGatedBlock(m_Source, *loop.m_Body)) {
        return;
    }
    const auto& limit = *loop.m_Condition->m_Args[1];
    const auto& first = loop.m_Body->m_Statements.front();
    const auto& last = loop.m_Body->m_Statements.back();
    const auto use = m_UsedSymbols.Lookup(counter.m_Symbol);
    if (limit.m_Kind != Expr::Kind::Name || limit.m_Symbol < 0 || limit.m_Type != counter.m_Type ||
        limit.m_Symbol == counter.m_Symbol || !bound_value(addend(first.Get()), counter.m_Symbol) ||
        first->m_Place->m_Symbol == limit.m_Symbol || first->m_Place->m_Symbol == counter.m_Symbol ||
        !unit_step(last.Get(), counter.m_Symbol) || !use || use->m_Last > loop.m_Span.m_End ||
        UsedInInactiveBlock(counter.m_Name.Str())) {
        return;
    }
    suggest(Idiom::manual_while_range, loop.m_Span, counter.m_Span,
            "use a half-open range from zero to the stable bound. The counter advances once per "
            "iteration",
            {}, counter.m_Span);
}
bool standard_call(const Expr& call, std::string_view name) {
    const auto* target = m_Targets.Find(m_Program, call);
    return target && target->m_Owner->m_ShippedStd && target->m_Function->m_Name == name;
}
void iterator_loop(const Stmt& st) {
    if (!enabled(Idiom::manual_iterator_loop) || !st.m_Condition ||
        st.m_Condition->m_Kind != Expr::Kind::Boolean || st.m_Condition->m_Text != "true" || !st.m_Body ||
        st.m_Body->m_UnsafeBlock || st.m_Body->m_Statements.size() != 3 ||
        ConditionGatedBlock(m_Source, *st.m_Body)) {
        return;
    }
    const auto& step = *st.m_Body->m_Statements[0];
    const auto& guard = *st.m_Body->m_Statements[1];
    const auto* exit = sole(guard.m_Body.Get());
    const auto* use = addend(st.m_Body->m_Statements[2].Get());
    if (step.m_Kind != Stmt::Kind::Binding || step.m_MutableBinding || !step.m_Expr ||
        step.m_Expr->m_Args.size() != 1 || step.m_Expr->m_Args.front()->m_Kind != Expr::Kind::Borrow ||
        guard.m_Kind != Stmt::Kind::If || guard.m_Otherwise || !guard.m_Condition ||
        guard.m_Condition->m_Kind != Expr::Kind::OptionalTest || guard.m_Condition->m_Text != "==" ||
        guard.m_Condition->m_Args.size() != 1 ||
        !bound_value(guard.m_Condition->m_Args[0].Get(), step.m_Symbol) || !exit ||
        exit->m_Kind != Stmt::Kind::Break) {
        return;
    }
    const auto& final = *st.m_Body->m_Statements[2];
    const auto& borrow = *step.m_Expr->m_Args.front();
    if (borrow.m_Args.size() != 1 || borrow.m_Args[0]->m_Kind != Expr::Kind::Name ||
        borrow.m_Args[0]->m_Symbol < 0) {
        return;
    }
    if (final.m_Kind == Stmt::Kind::IfLet && !final.m_MutableBinding && !final.m_Otherwise &&
        bound_value(final.m_Condition.Get(), step.m_Symbol)) {
        // The guarded binding can replace both tests only if the body neither advances
        // the iterator again nor retains a separate reference to the old optional.
        const auto last_in_loop = [&](int symbol, Span at) {
            auto it = m_UsedSymbols.Lookup(symbol);
            return it && it->m_Last <= at.m_End;
        };
        if (!last_in_loop(step.m_Symbol, final.m_Condition->m_Span) ||
            !last_in_loop(borrow.m_Args[0]->m_Symbol, step.m_Expr->m_Span) ||
            !(standard_call(*step.m_Expr, "Split.next") ||
              standard_call(*step.m_Expr, "RangeIter.next"))) {
            return;
        }
    } else if (!use || use->m_Kind != Expr::Kind::Binary || use->m_Text != "??" || use->m_Args.size() != 2 ||
               !bound_value(use->m_Args[0].Get(), step.m_Symbol) ||
               !literal_number(use->m_Args[1].Get(), 0) ||
               !standard_call(*step.m_Expr, "RangeIter.next")) {
        return;
    }
    suggest(Idiom::manual_iterator_loop, st.m_Span, st.m_Span,
            "use while let with the same next() call to borrow the iterator once per step", {},
            step.m_Expr->m_Span);
}
void reserve_new(const Stmt& st, const Stmt& next) {
    if (!enabled(Idiom::reserve_after_new) || !st.m_MutableBinding || !st.m_Expr ||
        !st.m_Expr->m_Args.empty() || next.m_Kind != Stmt::Kind::Expression || !next.m_Expr ||
        next.m_Expr->m_Args.size() != 2) {
        return;
    }
    const auto& receiver = *next.m_Expr->m_Args[0];
    const auto& amount = *next.m_Expr->m_Args[1];
    const bool stable_length = amount.m_Kind == Expr::Kind::Length && amount.m_Args.size() == 1 &&
                               underlying_slice(*amount.m_Args.front());
    if (receiver.m_Kind != Expr::Kind::Borrow || receiver.m_Args.size() != 1 ||
        !bound_value(receiver.m_Args.front().Get(), st.m_Symbol) ||
        !(simple_value(amount) || stable_length) || amount.m_Type != Type{"usize"} ||
        !standard_call(*st.m_Expr, "ArrayList.new") ||
        !standard_call(*next.m_Expr, "ArrayList.reserve")) {
        return;
    }
    suggest(Idiom::reserve_after_new, st.m_Expr->m_Span, st.m_Span,
            "use ArrayList.with_capacity with the same initial reservation and default allocator",
            {}, next.m_Expr->m_Span);
}
// A wrapper that only fixes flags and forwards all of its own arguments
// already gives the operation a name at the calling boundary.
bool flag_wrapper(const Expr& call) const {
    const auto* single = sole(m_Enclosing->m_Body.Get());
    if (!single || m_Enclosing->m_Parameters.empty() ||
        (single->m_Kind != Stmt::Kind::Return && single->m_Kind != Stmt::Kind::Expression) ||
        single->m_Expr.Get() != &call) {
        return false;
    }
    size_t param = 0;
    for (const auto& arg : call.m_Args) {
        if (arg->m_Kind == Expr::Kind::Boolean) {
            continue;
        }
        if (param == m_Enclosing->m_Parameters.size() ||
            !bound_value(arg.Get(), m_Enclosing->m_Parameters[param].m_Symbol)) {
            return false;
        }
        ++param;
    }
    return param == m_Enclosing->m_Parameters.size();
}
void boolean_runs(const Expr& call, Span statement) {
    if (!enabled(Idiom::adjacent_boolean_arguments) || !m_Enclosing || m_Enclosing->m_Test ||
        m_Enclosing->m_Bench || m_Enclosing->m_CAbi != Function::CAbi::None || call.m_Args.size() < 2 ||
        m_Enclosing->m_Name.starts_with('$') || call.m_InstanceCall) {
        return;
    }
    const auto literal = [&](size_t i) {
        const auto& e = *call.m_Args[i];
        return e.m_Kind == Expr::Kind::Boolean && e.m_Type == Type{"bool"} &&
               e.m_Span.m_Start >= call.m_Span.m_Start && e.m_Span.m_End <= call.m_Span.m_End &&
               e.m_Span.m_Start < e.m_Span.m_End && TextOf(m_Source, e.m_Span) == e.m_Text;
    };
    for (size_t i = 0; i < call.m_Args.size();) {
        const size_t first = i++;
        if (!literal(first)) {
            continue;
        }
        while (i < call.m_Args.size() && literal(i)) {
            ++i;
        }
        if (i - first < 2) {
            continue;
        }
        const auto* target = m_Targets.Find(m_Program, call);
        if (!target || flag_wrapper(call)) {
            return;
        }
        const auto& f = *target->m_Function;
        if (f.m_Parameters.size() != call.m_Args.size() || f.m_Name.starts_with('$') ||
            !f.m_Generics.empty() || f.m_Test || f.m_Bench) {
            return;
        }
        bool named = true;
        std::string flags;
        for (size_t j = first; j < i; ++j) {
            const auto& p = f.m_Parameters[j];
            if (p.m_Type != Type{"bool"} || p.m_Name.empty() || p.m_Name == "_" ||
                p.m_Name.starts_with('$') ||
                (j > first && call.m_Args[j - 1]->m_Span.m_End > call.m_Args[j]->m_Span.m_Start)) {
                named = false;
                break;
            }
            if (j != first) {
                flags += ", ";
            }
            flags += p.m_Name + " is " + call.m_Args[j]->m_Text;
        }
        if (!named) {
            continue;
        }
        suggest(Idiom::adjacent_boolean_arguments,
                {call.m_Args[first]->m_Span.m_Start, call.m_Args[i - 1]->m_Span.m_End}, statement,
                "consecutive boolean literals set these flags in " + f.m_Name + ": " + flags +
                    ". Consider a named operation or an options type",
                {}, target->m_Owner == &m_Unit ? f.m_Parameters[first].m_Span : Span{});
    }
}
void idiom_statement(const Stmt& st, const Stmt* next) {
    if (st.m_RangeFor) {
        manual_index(st);
    }
    if (st.m_Kind == Stmt::Kind::Binding && next) {
        if (next->m_Kind == Stmt::Kind::While) {
            while_range(st, *next);
        }
        if (next->m_Kind == Stmt::Kind::Expression) {
            reserve_new(st, *next);
        }
    }
    if (st.m_Kind == Stmt::Kind::While) {
        iterator_loop(st);
    }
    if (st.m_Kind == Stmt::Kind::Return || st.m_Kind == Stmt::Kind::Binding) {
        forward_result(st, next);
    }
    if (st.m_Kind == Stmt::Kind::IfLet) {
        optional_result(st, next);
    }
    if (st.m_Kind == Stmt::Kind::If || st.m_Kind == Stmt::Kind::IfLet) {
        guards(st, next);
    }
}
