// First-party checks use the same checked tree and symbol identities as the idiom lints.
// Never infer whether a rewrite is safe from a name alone.
void boolean_parameters(const Function& f) {
    if (!f.m_PublicSymbol || !f.m_Body || f.m_CAbi != Function::CAbi::None || f.m_Test || f.m_Bench ||
        f.m_Builtin || f.m_Placeholder || f.m_Name.starts_with('$') || m_ConformanceFns.contains(&f) ||
        f.m_ConformanceStatement || f.m_BoundInterface || f.m_DynInterface) {
        return;
    }
    for (size_t i = 0; i < f.m_Parameters.size();) {
        const auto first = i;
        while (i < f.m_Parameters.size() && f.m_Parameters[i].m_Type == Type{"bool"}) {
            ++i;
        }
        if (i - first > 1) {
            const auto& a = f.m_Parameters[first];
            const auto& b = f.m_Parameters[i - 1];
            suggest(Idiom::ambiguous_boolean_parameters, {a.m_Span.m_Start, b.m_Span.m_End}, f.m_Span,
                    "adjacent public boolean parameters from " + a.m_Name + " to " + b.m_Name +
                        " hide intent at call sites. Consider named modes or options");
        }
        ++i;
    }
}
void quality_statement(const Stmt& st, const Stmt* next) {
    if (st.m_Kind == Stmt::Kind::If && st.m_Condition) {
        const auto& test = *st.m_Condition;
        if (enabled(Idiom::constant_boolean_condition) && test.m_Kind == Expr::Kind::Boolean &&
            (TextOf(m_Source, test.m_Span) == "true" || TextOf(m_Source, test.m_Span) == "false")) {
            suggest(Idiom::constant_boolean_condition, test.m_Span, st.m_Span,
                    "literal condition always selects the same path");
        } else if (enabled(Idiom::identical_branch_bodies) && plain_condition(test) &&
                   !comment_in(st.m_Span) &&
                   same_exit(sole(st.m_Body.Get()), sole(st.m_Otherwise.Get()))) {
            suggest(Idiom::identical_branch_bodies, st.m_Span, st.m_Span,
                    "both branches return the same value. Check whether a case is missing");
        }
        return;
    }
    if (st.m_Kind != Stmt::Kind::Binding || st.m_Symbol < 0 || !st.m_Expr || st.m_AsyncLet ||
        st.m_DestructurePart || st.m_DestructureEnd || !scalar_value(st.m_Type) || st.m_Name.Empty() ||
        st.m_Name[0] == '$' || st.m_Name[0] == '_' || st.m_Span.m_Start >= st.m_Expr->m_Span.m_Start) {
        return;
    }
    const Span header{st.m_Span.m_Start, st.m_Expr->m_Span.m_Start};
    const auto binding = TextOf(m_Source, header);
    if (!binding.starts_with(st.m_MutableBinding ? "var " : "let ")) {
        return;
    }
    if (st.m_MutableBinding && enabled(Idiom::unnecessary_mutability)) {
        const auto use = m_UsedSymbols.Lookup(st.m_Symbol);
        if (use && !use->m_NeedsMutability && !UsedInInactiveBlock(st.m_Name.Str())) {
            suggest(Idiom::unnecessary_mutability, {header.m_Start, header.m_Start + 3}, st.m_Span,
                    "scalar local " + st.m_Name.Str() + " is never mutated. Consider let");
        }
    }
    if (enabled(Idiom::shadowed_local)) {
        for (const auto& p : m_Enclosing->m_Parameters) {
            if (p.m_Symbol >= 0 && p.m_Symbol != st.m_Symbol && p.m_Name == st.m_Name.Str()) {
                suggest(Idiom::shadowed_local, FindIdentSpan(m_Source, header, st.m_Name), st.m_Span,
                        "local " + p.m_Name + " hides a parameter", {}, p.m_Span);
                break;
            }
        }
    }
    if (enabled(Idiom::redundant_binding) && !st.m_MutableBinding &&
        bound_value(returned(next), st.m_Symbol) && simple_value(*st.m_Expr) &&
        st.m_Type == st.m_Expr->m_Type && st.m_Type == m_Enclosing->m_Result &&
        binding.find(':') == std::string_view::npos &&
        !comment_in({st.m_Span.m_Start, next->m_Span.m_End}) && !UsedInInactiveBlock(st.m_Name.Str())) {
        suggest(Idiom::redundant_binding, st.m_Span, st.m_Span,
                "consider returning the scalar value directly", {}, next->m_Span);
    }
}
void quality_expression(const Expr& e, Span statement) {
    if (e.m_Kind == Expr::Kind::Dereference && enabled(Idiom::redundant_borrow) && e.m_Args.size() == 1 &&
        scalar_value(e.m_Type)) {
        const auto& operand = *e.m_Args.front();
        if (operand.m_Kind == Expr::Kind::Borrow && operand.m_Text == "&" && operand.m_Args.size() == 1 &&
            operand.m_Args.front()->m_Kind == Expr::Kind::Name && operand.m_Args.front()->m_Symbol >= 0 &&
            operand.m_Args.front()->m_Type == e.m_Type && TextOf(m_Source, e.m_Span).starts_with("*&")) {
            suggest(Idiom::redundant_borrow, e.m_Span, statement,
                    "read the local directly instead of dereferencing its shared borrow");
        }
    }
    if (e.m_Kind != Expr::Kind::Call || e.m_Args.empty()) {
        return;
    }
    if (m_LoopDepth && enabled(Idiom::allocation_in_loop) &&
        (standard_call(e, "ArrayList.with_capacity") ||
         standard_call(e, "ArrayList.with_capacity_in") ||
         standard_call(e, "ArrayList.try_with_capacity") ||
         standard_call(e, "ArrayList.try_with_capacity_in")) &&
        !literal_number(e.m_Args.front().Get(), 0)) {
        suggest(Idiom::allocation_in_loop, e.m_Span, statement,
                "review repeated list allocation in this loop. Retain separate owners when needed");
    }
    if (enabled(Idiom::unnecessary_clone) && e.m_Args.size() == 1) {
        const auto& arg = *e.m_Args.front();
        if (arg.m_Kind != Expr::Kind::Borrow || arg.m_Args.size() != 1) {
            return;
        }
        const auto* value = arg.m_Args.front().Get();
        if (value->m_Kind == Expr::Kind::Temporary && value->m_Args.size() == 1) {
            value = value->m_Args.front().Get();
        }
        if (value->m_Kind == Expr::Kind::Call && standard_call(*value, "String.clone") &&
            (standard_call(e, "String.len") || standard_call(e, "String.is_empty"))) {
            suggest(Idiom::unnecessary_clone, value->m_Span, statement,
                    "read the original string length without cloning the string");
        }
    }
}
