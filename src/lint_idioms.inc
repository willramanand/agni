// Methods of Linter, run as part of its checked statement/expression walk.
// Never build a new frontend or reparse a proposed replacement here.
auto Enabled(Idiom rule) const -> bool {
    return m_Rules.m_Policy.m_Settings[static_cast<size_t>(rule)].m_Level != LintLevel::Off;
}
auto CommentIn(Span span) const -> bool {
    const auto k_It = std::lower_bound(m_Index.m_Comments.begin(), m_Index.m_Comments.end(), span.m_Start,
                                       [](Span c, size_t pos) { return c.m_End <= pos; });
    return k_It != m_Index.m_Comments.end() && k_It->m_Start < span.m_End;
}
void Suggest(Idiom id, Span span, Span site, std::string message,
             std::optional<std::string> edit = {}, Span related = {}) {
    if (span.m_Start >= span.m_End || span.m_End > m_Source.m_Text.size() || IsInactive(span)) {
        return;
    }
    const auto& rule = IdiomRule(id);
    const auto k_Level = m_Rules.m_Policy.m_Settings[static_cast<size_t>(id)].m_Level;
    if (k_Level == LintLevel::Off) {
        return;
    }
    Diagnostic d;
    d.m_Span = span;
    d.m_Message = std::move(message);
    if (edit && !CommentIn(span)) {
        d.m_Fix = std::move(edit);
    }
    if (related.m_Start < related.m_End) {
        d.m_Related.emplace_back(m_Source.Locate(related), "related branch or operation");
    }
    d.m_Facts.emplace(rule.m_Kind, rule.m_Name, "lint");
    m_Rules.Report(std::move(d), rule, k_Level, site, m_CurrentFnSpan);
}
static auto SimpleValue(const Expr& e) -> bool {
    if (e.m_Kind == Expr::Kind::Name) {
        return e.m_Symbol >= 0;
    }
    return e.m_Kind == Expr::Kind::Boolean || e.m_Kind == Expr::Kind::Integer;
}
static auto PlainCondition(const Expr& e) -> bool {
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
    return SimpleValue(a) && SimpleValue(b) && (a.m_Type.Integer() || a.m_Type == Type{"bool"}) &&
           a.m_Type == b.m_Type;
}
static auto Sole(const Stmt* block) -> const Stmt* {
    if (!block || block->m_Kind != Stmt::Kind::Block || block->m_UnsafeBlock || block->m_ForIn ||
        block->m_RangeFor || block->m_Statements.size() != 1) {
        return nullptr;
    }
    return block->m_Statements.front().Get();
}
static auto Returned(const Stmt* s) -> const Expr* {
    return s && s->m_Kind == Stmt::Kind::Return ? s->m_Expr.Get() : nullptr;
}
static auto SameExit(const Stmt* a, const Stmt* b) -> bool {
    if (!a || !b || a->m_Kind != Stmt::Kind::Return || b->m_Kind != Stmt::Kind::Return) {
        return false;
    }
    if (!a->m_Expr || !b->m_Expr) {
        return !a->m_Expr && !b->m_Expr;
    }
    const auto& l = *a->m_Expr;
    const auto& r = *b->m_Expr;
    return l.m_Type == r.m_Type && (l.m_Type.Integer() || l.m_Type == Type{"bool"}) && SimpleValue(l) &&
           l.m_Kind == r.m_Kind && l.m_Symbol == r.m_Symbol && l.m_Text == r.m_Text;
}
// Require an imported, shipped method declaration on the checked receiver.
// Cache absence too. A lookup is needed only after a candidate has matched.
auto VisibleMethod(std::string_view method, std::optional<const Function*>& cached) -> bool {
    if (!cached) {
        const auto k_Lookup = [&](const Unit& owner) -> const Function* {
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
        cached = k_Lookup(m_Unit);
        for (const auto& [k_Alias, k_Target] : m_Unit.m_Imports) {
            if (*cached) {
                break;
            }
            if (k_Target < m_Program.m_Units.size()) {
                cached = k_Lookup(*m_Program.m_Units[k_Target]);
            }
        }
    }
    return *cached && *cached != m_Enclosing;
}
void LengthTest(const Expr& e, Span site) {
    if (e.m_Kind != Expr::Kind::Binary || !Enabled(Idiom::LenZero) || e.m_Args.size() != 2 ||
        !e.m_LinkName.Empty() || !(e.m_Type == Type{"bool"})) {
        return;
    }
    const bool k_Reversed = e.m_Args[0]->m_Kind == Expr::Kind::Integer;
    const auto& zero = *e.m_Args[k_Reversed ? 0 : 1];
    const auto& len = *e.m_Args[k_Reversed ? 1 : 0];
    if (zero.m_Kind != Expr::Kind::Integer || zero.m_Literal != Expr::Literal::Number || !zero.m_Constant ||
        *zero.m_Constant != Wide{0} || len.m_Kind != Expr::Kind::Length || len.m_Args.size() != 1 ||
        !(len.m_Type == Type{"usize"})) {
        return;
    }
    const bool k_Negate = e.m_Text == "!=" || e.m_Text == (k_Reversed ? "<" : ">");
    if (!k_Negate && e.m_Text != "==") {
        return;
    }
    const Expr* base = len.m_Args[0].Get();
    if (base->m_Kind == Expr::Kind::Dereference && base->m_Args.size() == 1) {
        base = base->m_Args[0].Get();
    }
    if (base->m_Kind != Expr::Kind::Name || base->m_Symbol < 0 || !base->m_Type.Slice() ||
        base->m_Type.ContainsMutableBorrow() || !base->m_Type.m_Element ||
        !base->m_Type.m_Element->m_Element || base->m_Type.m_Element->m_Element->ContainsBorrow() ||
        !VisibleMethod("Slice.is_empty", m_SliceEmpty)) {
        return;
    }
    // The normalized receiver can inherit the entire call's span. The checked name
    // identifies the local. Offer an edit only when the source mapping is exact.
    const std::string k_Replacement = (k_Negate ? "!" : "") + base->m_Text + ".is_empty()";
    const bool k_Exact = TextOf(m_Source, len.m_Span) == base->m_Text + ".len()" && !e.m_Parenthesized &&
                         !len.m_Parenthesized;
    Suggest(Idiom::LenZero, e.m_Span, site, "test the slice directly with " + k_Replacement,
            k_Exact ? std::optional<std::string>(k_Replacement) : std::nullopt);
}
void Guards(const Stmt& st, const Stmt* next) {
    if (!m_Enclosing || !st.m_Condition || !st.m_Body || IsInactive(st.m_Span) ||
        ConditionGatedBlock(m_Source, *st.m_Body)) {
        return;
    }
    const auto& cond = *st.m_Condition;
    const auto* first = Sole(st.m_Body.Get());
    const auto* yes = Returned(first);
    const auto* alternate = st.m_Otherwise ? Sole(st.m_Otherwise.Get()) : next;
    const auto* no = Returned(alternate);
    if (st.m_Kind == Stmt::Kind::IfLet) {
        if (Enabled(Idiom::ManualNullDefault) && yes && no && cond.m_Kind == Expr::Kind::Name &&
            cond.m_Symbol >= 0 && yes->m_Kind == Expr::Kind::Name && yes->m_Symbol == st.m_Symbol &&
            st.m_Symbol >= 0 && yes->m_Type == no->m_Type && yes->m_Type == m_Enclosing->m_Result &&
            (yes->m_Type.Integer() || yes->m_Type == Type{"bool"}) && !st.m_MutableBinding) {
            Suggest(Idiom::ManualNullDefault, st.m_Span, st.m_Span,
                    "return the optional with ?? to evaluate the fallback only on absence", {},
                    no->m_Span);
        }
        return;
    }
    if (st.m_Kind != Stmt::Kind::If || !PlainCondition(cond)) {
        return;
    }
    if (Enabled(Idiom::NeedlessBoolReturn) && yes && no && yes->m_Kind == Expr::Kind::Boolean &&
        no->m_Kind == Expr::Kind::Boolean && yes->m_Text != no->m_Text && m_Enclosing->m_Result == Type{"bool"} &&
        yes->m_Type == m_Enclosing->m_Result && no->m_Type == m_Enclosing->m_Result) {
        const Span k_Whole{st.m_Span.m_Start, st.m_Otherwise ? st.m_Span.m_End : alternate->m_Span.m_End};
        const auto k_Operand = TextOf(m_Source, cond.m_Span);
        const auto k_Original = TextOf(m_Source, k_Whole);
        std::optional<std::string> edit;
        if (!k_Operand.empty() && k_Original.starts_with("if") &&
            k_Original.ends_with(st.m_Otherwise ? "}" : ";") && !CommentIn(k_Whole)) {
            std::string value(k_Operand);
            if (yes->m_Text == "false") {
                value = "!(" + value + ")";
            }
            edit = "return " + value + ";";
        }
        Suggest(Idiom::NeedlessBoolReturn, k_Whole, st.m_Span,
                yes->m_Text == "false" ? "return the negated condition directly"
                                     : "return the boolean condition directly",
                std::move(edit), no->m_Span);
        return;
    }
    if (!st.m_Otherwise) {
        if (Enabled(Idiom::CollapsibleIf) && first && first->m_Kind == Stmt::Kind::If &&
            !first->m_Otherwise && first->m_Condition && PlainCondition(*first->m_Condition)) {
            Suggest(Idiom::CollapsibleIf, st.m_Span, st.m_Span,
                    "combine these conditions in order with &&", {}, first->m_Condition->m_Span);
        }
        if (Enabled(Idiom::DuplicateGuardBody) && next && next->m_Kind == Stmt::Kind::If &&
            !next->m_Otherwise && next->m_Condition && PlainCondition(*next->m_Condition) &&
            SameExit(first, Sole(next->m_Body.Get()))) {
            Suggest(Idiom::DuplicateGuardBody, st.m_Span, st.m_Span,
                    "combine these guards in order with || to share their return", {}, next->m_Span);
        }
        return;
    }
    if (Enabled(Idiom::BranchAssignment) && first && alternate && first->m_Kind == Stmt::Kind::Assign &&
        alternate->m_Kind == Stmt::Kind::Assign && first->m_Op == "=" && alternate->m_Op == "=" &&
        first->m_Place && alternate->m_Place && first->m_Place->m_Kind == Expr::Kind::Name &&
        alternate->m_Place->m_Kind == Expr::Kind::Name && first->m_Place->m_Symbol >= 0 &&
        first->m_Place->m_Symbol == alternate->m_Place->m_Symbol && first->m_Expr && alternate->m_Expr &&
        first->m_Expr->m_Type == alternate->m_Expr->m_Type && first->m_Place->m_Type == first->m_Expr->m_Type &&
        (first->m_Expr->m_Type.Integer() || first->m_Expr->m_Type == Type{"bool"}) &&
        SimpleValue(*first->m_Expr) && SimpleValue(*alternate->m_Expr)) {
        Suggest(Idiom::BranchAssignment, st.m_Span, st.m_Span,
                "assign this local once from an if expression", {}, alternate->m_Span);
    }
    if (Enabled(Idiom::ElseAfterExit) && first && alternate &&
        StmtTerminates(m_Source, *st.m_Body) && first->m_Kind == Stmt::Kind::Return &&
        alternate->m_Kind == Stmt::Kind::Return && !ConditionGatedBlock(m_Source, *st.m_Otherwise)) {
        Suggest(Idiom::ElseAfterExit, st.m_Otherwise->m_Span, st.m_Span,
                "the first branch returns. Move the final return after the if", {}, first->m_Span);
    }
}

static auto ScalarValue(const Type& type) -> bool {
    return type.Integer() || type == Type{"bool"};
}
static auto ResultArg(const Expr* e, std::string_view name) -> const Expr* {
    if (!e || e->m_Kind != Expr::Kind::Variant || !e->m_ResultConstructor || e->m_Text != name ||
        e->m_Args.size() != 1) {
        return nullptr;
    }
    return e->m_Args[0].Get();
}
static auto BoundValue(const Expr* e, int symbol) -> bool {
    return e && e->m_Kind == Expr::Kind::Name && symbol >= 0 && e->m_Symbol == symbol;
}
static auto PlainArm(const MatchArm& arm) -> bool {
    return !arm.m_Wildcard && !arm.m_Guard && arm.m_Alternatives.empty() && !arm.m_OrGroup &&
           arm.m_TargetConditions.empty() && arm.m_FieldTests.empty();
}
auto ForwardsError(const Expr& e, const Type& inner, int symbol) const -> bool {
    if (!m_Enclosing->m_Result.m_Error || !(e.m_Type == *m_Enclosing->m_Result.m_Error)) {
        return false;
    }
    if (inner == e.m_Type) {
        return BoundValue(&e, symbol);
    }
    if (e.m_Kind != Expr::Kind::Variant || e.m_Symbol < 0 || e.m_Args.size() != 1 ||
        !BoundValue(e.m_Args[0].Get(), symbol)) {
        return false;
    }
    const auto k_It = m_Program.m_Enumerations->find(e.m_Type.m_Name.Str());
    if (k_It == m_Program.m_Enumerations->end()) {
        return false;
    }
    const auto& variants = k_It->second->m_Variants;
    const auto k_V = static_cast<size_t>(e.m_Symbol);
    return k_V < variants.size() && variants[k_V].m_Wraps && variants[k_V].m_Fields.size() == 1 &&
           variants[k_V].m_Fields[0].m_Type == inner;
}
void ResultMatch(const Expr& e, Span statement) {
    if (!m_Enclosing || e.m_Kind != Expr::Kind::Match || e.m_Args.size() != 1 || e.m_Arms.size() != 2 ||
        !PlainArm(*e.m_Arms[0]) || !PlainArm(*e.m_Arms[1])) {
        return;
    }
    const auto& input = e.m_Args.front()->m_Type;
    if (input.m_Form != Type::Form::Result || !input.m_Error || !input.m_Element ||
        !ScalarValue(*input.m_Element) || input.m_Error->ContainsBorrow() ||
        input.m_Error->NeedsCleanup() || !input.m_Error->Copyable()) {
        return;
    }
    const auto& ok = *e.m_Arms[e.m_Arms[0]->m_Variant == ".ok" ? 0 : 1];
    const auto& err = *e.m_Arms[e.m_Arms[0]->m_Variant == ".err" ? 0 : 1];
    if (ok.m_Variant != ".ok" || err.m_Variant != ".err" || ok.m_Symbols.size() != 1 ||
        err.m_Symbols.size() != 1 || !ok.m_Positional || !err.m_Positional) {
        return;
    }
    const auto* failure = Returned(Sole(err.m_Body.Get()));
    if (!failure) {
        return;
    }
    const auto* payload = ResultArg(failure, ".err");
    if (Enabled(Idiom::ManualTry) && payload && ok.m_Expr &&
        BoundValue(ok.m_Expr.Get(), ok.m_Symbols.front()) && e.m_Type == *input.m_Element &&
        ok.m_Expr->m_Type == e.m_Type && ForwardsError(*payload, *input.m_Error, err.m_Symbols.front())) {
        Suggest(Idiom::ManualTry, e.m_Span, statement,
                "use try on the input to propagate this error and bind its successful value", {},
                err.m_Span);
        return;
    }
    if (Enabled(Idiom::NestedSuccessPath) && e.m_StatementMatch && ok.m_Body &&
        ok.m_Symbols.front() >= 0 && ok.m_Body->m_Kind == Stmt::Kind::Block &&
        ok.m_Body->m_Statements.size() == 2 && !ok.m_Body->m_UnsafeBlock &&
        !ConditionGatedBlock(m_Source, *ok.m_Body) && !ConditionGatedBlock(m_Source, *err.m_Body)) {
        const auto& first = *ok.m_Body->m_Statements[0];
        const auto& last = *ok.m_Body->m_Statements[1];
        if (first.m_Kind == Stmt::Kind::Binding && ScalarValue(first.m_Type) && !first.m_AsyncLet &&
            !first.m_DestructurePart && last.m_Kind == Stmt::Kind::Return && last.m_Expr &&
            !last.m_Expr->m_Type.ContainsBorrow()) {
            Suggest(Idiom::NestedSuccessPath, ok.m_Span, statement,
                    "bind the successful payload with a small match, keep the early error return, "
                    "then continue",
                    {}, err.m_Span);
        }
    }
}
void NestedPattern(const Expr& e, Span statement) {
    if (!Enabled(Idiom::CollapsibleMatch) || e.m_Kind != Expr::Kind::Match || e.m_Args.size() != 1 ||
        e.m_Arms.size() < 2 || !ScalarValue(e.m_Type) || !e.m_Args.front()->m_Type.Copyable() ||
        e.m_Args.front()->m_Type.ContainsBorrow() || e.m_Args.front()->m_Type.NeedsCleanup()) {
        return;
    }
    for (const auto& arm : e.m_Arms) {
        if (!PlainArm(*arm)) {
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
            !BoundValue(inner.m_Args.front().Get(), arm->m_Symbols.front()) ||
            !inner.m_Args.front()->m_Type.Copyable() || inner.m_Arms.size() < 2 ||
            inner.m_Args.front()->m_Type.ContainsBorrow() ||
            !std::ranges::all_of(inner.m_Arms, [](const auto& a) {
                return a && PlainArm(*a) && a->m_Symbols.empty() && !a->m_Variant.empty() &&
                       a->m_Values.empty() && a->m_Expr && SimpleValue(*a->m_Expr);
            })) {
            continue;
        }
        Suggest(Idiom::CollapsibleMatch, inner.m_Span, statement,
                "match these exhaustive variants directly inside the outer payload pattern", {},
                arm->m_Span);
    }
}
void ForwardResult(const Stmt& st, const Stmt* next) {
    if (!Enabled(Idiom::RedundantResultRewrap) || !m_Enclosing ||
        m_Enclosing->m_Result.m_Form != Type::Form::Result || !m_Enclosing->m_Result.m_Element ||
        !ScalarValue(*m_Enclosing->m_Result.m_Element) || m_Enclosing->m_Result.ContainsBorrow() ||
        m_Enclosing->m_Result.NeedsCleanup()) {
        return;
    }
    const auto* step = ResultArg(Returned(&st), ".ok");
    if (st.m_Kind == Stmt::Kind::Binding && st.m_Expr && !st.m_MutableBinding && !st.m_AsyncLet &&
        BoundValue(ResultArg(Returned(next), ".ok"), st.m_Symbol)) {
        step = st.m_Expr.Get();
    }
    if (!step || step->m_Kind != Expr::Kind::Try || step->m_Args.size() != 1 ||
        step->m_Type != *m_Enclosing->m_Result.m_Element || step->m_Args[0]->m_Type != m_Enclosing->m_Result ||
        step->m_Args[0]->m_Kind != Expr::Kind::Call) {
        return;
    }
    Suggest(Idiom::RedundantResultRewrap, st.m_Span, st.m_Span,
            "return the identical result directly instead of reconstructing ok", {},
            step->m_Args[0]->m_Span);
}
void OptionalResult(const Stmt& st, const Stmt* next) {
    if (!Enabled(Idiom::ManualOkOr) || st.m_Kind != Stmt::Kind::IfLet || !st.m_Condition ||
        st.m_Condition->m_Kind != Expr::Kind::Name || st.m_Condition->m_Symbol < 0 || st.m_MutableBinding ||
        !m_Enclosing || m_Enclosing->m_Result.m_Form != Type::Form::Result ||
        !VisibleMethod("Option.ok_or", m_OptionOkOr)) {
        return;
    }
    const auto* success = ResultArg(Returned(Sole(st.m_Body.Get())), ".ok");
    const auto* failure =
        ResultArg(Returned(st.m_Otherwise ? Sole(st.m_Otherwise.Get()) : next), ".err");
    if (!BoundValue(success, st.m_Symbol) || !ScalarValue(success->m_Type) ||
        !m_Enclosing->m_Result.m_Element || success->m_Type != *m_Enclosing->m_Result.m_Element || !failure ||
        failure->m_Kind != Expr::Kind::Variant || !failure->m_Args.empty() || !failure->m_Type.Copyable() ||
        failure->m_Type.NeedsCleanup() || !m_Enclosing->m_Result.m_Error ||
        failure->m_Type != *m_Enclosing->m_Result.m_Error || ConditionGatedBlock(m_Source, *st.m_Body)) {
        return;
    }
    Suggest(Idiom::ManualOkOr, st.m_Span, st.m_Span,
            "convert this optional with ok_or and the same constant error", {}, failure->m_Span);
}
static auto Addend(const Stmt* st) -> const Expr* {
    if (!st || st->m_Kind != Stmt::Kind::Assign || st->m_Op != "+=" || !st->m_Place ||
        st->m_Place->m_Kind != Expr::Kind::Name || st->m_Place->m_Symbol < 0 || !st->m_Place->m_Type.Integer() ||
        !st->m_Expr || st->m_Expr->m_Kind != Expr::Kind::Binary || st->m_Expr->m_Text != "+" ||
        !st->m_Expr->m_LinkName.Empty() || st->m_Expr->m_Args.size() != 2 ||
        st->m_Expr->m_Args.front()->m_Kind != Expr::Kind::PlaceValue) {
        return nullptr;
    }
    return st->m_Expr->m_Args.back().Get();
}
static auto LiteralNumber(const Expr* e, int n) -> bool {
    return e && e->m_Kind == Expr::Kind::Integer && e->m_Literal == Expr::Literal::Number && e->m_Constant &&
           *e->m_Constant == Wide(n);
}
static auto UnitStep(const Stmt* st, int symbol) -> bool {
    return LiteralNumber(Addend(st), 1) && BoundValue(st->m_Place.Get(), symbol);
}
static auto UnderlyingSlice(const Expr& receiver) -> const Expr* {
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
auto ManualIndex(const Stmt& st) -> bool {
    if (!Enabled(Idiom::ManualIndexLoop) || !m_Enclosing || IsInactive(st.m_Span)) {
        return false;
    }
    const struct Stmt* loop = &st;
    const struct Stmt* init = st.m_Init.Get();
    const struct Stmt* action = Sole(st.m_Body.Get());
    const Expr* length = nullptr;
    int induction = -1;
    if (st.m_RangeFor && st.m_Kind == Stmt::Kind::Block && st.m_Statements.size() == 3) {
        const auto& end = *st.m_Statements[0];
        init = st.m_Statements[1].Get();
        loop = st.m_Statements[2].Get();
        if (end.m_Kind != Stmt::Kind::Binding || !loop->m_Body || loop->m_Body->m_Statements.size() != 2 ||
            !loop->m_Condition || loop->m_Condition->m_Args.size() != 2 ||
            !BoundValue(loop->m_Condition->m_Args[1].Get(), end.m_Symbol)) {
            return false;
        }
        const auto& visible = *loop->m_Body->m_Statements.front();
        if (visible.m_Kind != Stmt::Kind::Binding || !BoundValue(visible.m_Expr.Get(), init->m_Symbol)) {
            return false;
        }
        induction = visible.m_Symbol;
        length = end.m_Expr.Get();
        action = Sole(loop->m_Body->m_Statements.back().Get());
    } else if (st.m_Kind == Stmt::Kind::For && init && st.m_Condition && st.m_Condition->m_Args.size() == 2) {
        induction = init->m_Symbol;
        length = st.m_Condition->m_Args[1].Get();
    }
    const auto* selection = Addend(action);
    if (!selection || selection->m_Kind != Expr::Kind::Index || selection->m_Args.size() != 2 ||
        !BoundValue(selection->m_Args[1].Get(), induction) || !selection->m_Type.Integer() ||
        !length || length->m_Kind != Expr::Kind::Length || length->m_Args.size() != 1 || !init ||
        init->m_Kind != Stmt::Kind::Binding || !LiteralNumber(init->m_Expr.Get(), 0) ||
        init->m_Type != Type{"usize"} || loop->m_Kind != Stmt::Kind::For || !loop->m_Condition ||
        loop->m_Condition->m_Kind != Expr::Kind::Binary || loop->m_Condition->m_Text != "<" ||
        !BoundValue(loop->m_Condition->m_Args.front().Get(), init->m_Symbol) ||
        !UnitStep(loop->m_Increment.Get(), init->m_Symbol) || action->m_Place->m_Symbol == induction ||
        !loop->m_Body || ConditionGatedBlock(m_Source, *loop->m_Body)) {
        return false;
    }
    const auto* xs = UnderlyingSlice(*length->m_Args[0]);
    if (!xs || !BoundValue(UnderlyingSlice(*selection->m_Args[0]), xs->m_Symbol)) {
        return false;
    }
    Suggest(
        Idiom::ManualIndexLoop, st.m_Span, st.m_Span,
        "iterate directly over the slice and dereference each element. The index is only used here",
        {}, selection->m_Span);
    return true;
}
void WhileRange(const Stmt& counter, const Stmt& loop) {
    if (!Enabled(Idiom::ManualWhileRange) || !counter.m_MutableBinding || counter.m_Symbol < 0 ||
        !LiteralNumber(counter.m_Expr.Get(), 0) || counter.m_Type != Type{"usize"} ||
        !loop.m_Condition || loop.m_Condition->m_Kind != Expr::Kind::Binary || loop.m_Condition->m_Text != "<" ||
        loop.m_Condition->m_Args.size() != 2 ||
        !BoundValue(loop.m_Condition->m_Args[0].Get(), counter.m_Symbol) || !loop.m_Body ||
        loop.m_Body->m_UnsafeBlock || loop.m_Body->m_Statements.size() != 2 ||
        ConditionGatedBlock(m_Source, *loop.m_Body)) {
        return;
    }
    const auto& limit = *loop.m_Condition->m_Args[1];
    const auto& first = loop.m_Body->m_Statements.front();
    const auto& last = loop.m_Body->m_Statements.back();
    const auto k_Use = m_UsedSymbols.Lookup(counter.m_Symbol);
    if (limit.m_Kind != Expr::Kind::Name || limit.m_Symbol < 0 || limit.m_Type != counter.m_Type ||
        limit.m_Symbol == counter.m_Symbol || !BoundValue(Addend(first.Get()), counter.m_Symbol) ||
        first->m_Place->m_Symbol == limit.m_Symbol || first->m_Place->m_Symbol == counter.m_Symbol ||
        !UnitStep(last.Get(), counter.m_Symbol) || !k_Use || k_Use->m_Last > loop.m_Span.m_End ||
        UsedInInactiveBlock(counter.m_Name.Str())) {
        return;
    }
    Suggest(Idiom::ManualWhileRange, loop.m_Span, counter.m_Span,
            "use a half-open range from zero to the stable bound. The counter advances once per "
            "iteration",
            {}, counter.m_Span);
}
auto StandardCall(const Expr& call, std::string_view name) -> bool {
    const auto* target = m_Targets.Find(m_Program, call);
    return target && target->m_Owner->m_ShippedStd && target->m_Function->m_Name == name;
}
void IteratorLoop(const Stmt& st) {
    if (!Enabled(Idiom::ManualIteratorLoop) || !st.m_Condition ||
        st.m_Condition->m_Kind != Expr::Kind::Boolean || st.m_Condition->m_Text != "true" || !st.m_Body ||
        st.m_Body->m_UnsafeBlock || st.m_Body->m_Statements.size() != 3 ||
        ConditionGatedBlock(m_Source, *st.m_Body)) {
        return;
    }
    const auto& step = *st.m_Body->m_Statements[0];
    const auto& guard = *st.m_Body->m_Statements[1];
    const auto* exit = Sole(guard.m_Body.Get());
    const auto* use = Addend(st.m_Body->m_Statements[2].Get());
    if (step.m_Kind != Stmt::Kind::Binding || step.m_MutableBinding || !step.m_Expr ||
        step.m_Expr->m_Args.size() != 1 || step.m_Expr->m_Args.front()->m_Kind != Expr::Kind::Borrow ||
        guard.m_Kind != Stmt::Kind::If || guard.m_Otherwise || !guard.m_Condition ||
        guard.m_Condition->m_Kind != Expr::Kind::OptionalTest || guard.m_Condition->m_Text != "==" ||
        guard.m_Condition->m_Args.size() != 1 ||
        !BoundValue(guard.m_Condition->m_Args[0].Get(), step.m_Symbol) || !exit ||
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
        BoundValue(final.m_Condition.Get(), step.m_Symbol)) {
        // The guarded binding can replace both tests only if the body neither advances
        // the iterator again nor retains a separate reference to the old optional.
        const auto k_LastInLoop = [&](int symbol, Span at) {
            auto it = m_UsedSymbols.Lookup(symbol);
            return it && it->m_Last <= at.m_End;
        };
        if (!k_LastInLoop(step.m_Symbol, final.m_Condition->m_Span) ||
            !k_LastInLoop(borrow.m_Args[0]->m_Symbol, step.m_Expr->m_Span) ||
            !(StandardCall(*step.m_Expr, "Split.next") ||
              StandardCall(*step.m_Expr, "RangeIter.next"))) {
            return;
        }
    } else if (!use || use->m_Kind != Expr::Kind::Binary || use->m_Text != "??" || use->m_Args.size() != 2 ||
               !BoundValue(use->m_Args[0].Get(), step.m_Symbol) ||
               !LiteralNumber(use->m_Args[1].Get(), 0) ||
               !StandardCall(*step.m_Expr, "RangeIter.next")) {
        return;
    }
    Suggest(Idiom::ManualIteratorLoop, st.m_Span, st.m_Span,
            "use while let with the same next() call to borrow the iterator once per step", {},
            step.m_Expr->m_Span);
}
void ReserveNew(const Stmt& st, const Stmt& next) {
    if (!Enabled(Idiom::ReserveAfterNew) || !st.m_MutableBinding || !st.m_Expr ||
        !st.m_Expr->m_Args.empty() || next.m_Kind != Stmt::Kind::Expression || !next.m_Expr ||
        next.m_Expr->m_Args.size() != 2) {
        return;
    }
    const auto& receiver = *next.m_Expr->m_Args[0];
    const auto& amount = *next.m_Expr->m_Args[1];
    const bool k_StableLength = amount.m_Kind == Expr::Kind::Length && amount.m_Args.size() == 1 &&
                                UnderlyingSlice(*amount.m_Args.front());
    if (receiver.m_Kind != Expr::Kind::Borrow || receiver.m_Args.size() != 1 ||
        !BoundValue(receiver.m_Args.front().Get(), st.m_Symbol) ||
        !(SimpleValue(amount) || k_StableLength) || amount.m_Type != Type{"usize"} ||
        !StandardCall(*st.m_Expr, "ArrayList.new") ||
        !StandardCall(*next.m_Expr, "ArrayList.reserve")) {
        return;
    }
    Suggest(Idiom::ReserveAfterNew, st.m_Expr->m_Span, st.m_Span,
            "use ArrayList.with_capacity with the same initial reservation and default allocator",
            {}, next.m_Expr->m_Span);
}
// A wrapper that only fixes flags and forwards all of its own arguments
// already gives the operation a name at the calling boundary.
auto FlagWrapper(const Expr& call) const -> bool {
    const auto* single = Sole(m_Enclosing->m_Body.Get());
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
            !BoundValue(arg.Get(), m_Enclosing->m_Parameters[param].m_Symbol)) {
            return false;
        }
        ++param;
    }
    return param == m_Enclosing->m_Parameters.size();
}
void BooleanRuns(const Expr& call, Span statement) {
    if (!Enabled(Idiom::AdjacentBooleanArguments) || !m_Enclosing || m_Enclosing->m_Test ||
        m_Enclosing->m_Bench || m_Enclosing->m_CAbi != Function::CAbi::None || call.m_Args.size() < 2 ||
        m_Enclosing->m_Name.starts_with('$') || call.m_InstanceCall) {
        return;
    }
    const auto k_Literal = [&](size_t i) {
        const auto& e = *call.m_Args[i];
        return e.m_Kind == Expr::Kind::Boolean && e.m_Type == Type{"bool"} &&
               e.m_Span.m_Start >= call.m_Span.m_Start && e.m_Span.m_End <= call.m_Span.m_End &&
               e.m_Span.m_Start < e.m_Span.m_End && TextOf(m_Source, e.m_Span) == e.m_Text;
    };
    for (size_t i = 0; i < call.m_Args.size();) {
        const size_t k_First = i++;
        if (!k_Literal(k_First)) {
            continue;
        }
        while (i < call.m_Args.size() && k_Literal(i)) {
            ++i;
        }
        if (i - k_First < 2) {
            continue;
        }
        const auto* target = m_Targets.Find(m_Program, call);
        if (!target || FlagWrapper(call)) {
            return;
        }
        const auto& f = *target->m_Function;
        if (f.m_Parameters.size() != call.m_Args.size() || f.m_Name.starts_with('$') ||
            !f.m_Generics.empty() || f.m_Test || f.m_Bench) {
            return;
        }
        bool named = true;
        std::string flags;
        for (size_t j = k_First; j < i; ++j) {
            const auto& p = f.m_Parameters[j];
            if (p.m_Type != Type{"bool"} || p.m_Name.empty() || p.m_Name == "_" ||
                p.m_Name.starts_with('$') ||
                (j > k_First && call.m_Args[j - 1]->m_Span.m_End > call.m_Args[j]->m_Span.m_Start)) {
                named = false;
                break;
            }
            if (j != k_First) {
                flags += ", ";
            }
            flags += p.m_Name + " is " + call.m_Args[j]->m_Text;
        }
        if (!named) {
            continue;
        }
        Suggest(Idiom::AdjacentBooleanArguments,
                {call.m_Args[k_First]->m_Span.m_Start, call.m_Args[i - 1]->m_Span.m_End}, statement,
                "consecutive boolean literals set these flags in " + f.m_Name + ": " + flags +
                    ". Consider a named operation or an options type",
                {}, target->m_Owner == &m_Unit ? f.m_Parameters[k_First].m_Span : Span{});
    }
}
void IdiomStatement(const Stmt& st, const Stmt* next) {
    if (st.m_RangeFor) {
        ManualIndex(st);
    }
    if (st.m_Kind == Stmt::Kind::Binding && next) {
        if (next->m_Kind == Stmt::Kind::While) {
            WhileRange(st, *next);
        }
        if (next->m_Kind == Stmt::Kind::Expression) {
            ReserveNew(st, *next);
        }
    }
    if (st.m_Kind == Stmt::Kind::While) {
        IteratorLoop(st);
    }
    if (st.m_Kind == Stmt::Kind::Return || st.m_Kind == Stmt::Kind::Binding) {
        ForwardResult(st, next);
    }
    if (st.m_Kind == Stmt::Kind::IfLet) {
        OptionalResult(st, next);
    }
    if (st.m_Kind == Stmt::Kind::If || st.m_Kind == Stmt::Kind::IfLet) {
        Guards(st, next);
    }
}
