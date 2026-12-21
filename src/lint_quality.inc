// First-party checks use the same checked tree and symbol identities as the idiom lints.
// Never infer whether a rewrite is safe from a name alone.
void BooleanParameters(const Function& f) {
    if (!f.m_PublicSymbol || !f.m_Body || f.m_CAbi != Function::CAbi::None || f.m_Test || f.m_Bench ||
        f.m_Builtin || f.m_Placeholder || f.m_Name.starts_with('$') || m_ConformanceFns.contains(&f) ||
        f.m_ConformanceStatement || f.m_BoundInterface || f.m_DynInterface) {
        return;
    }
    for (size_t i = 0; i < f.m_Parameters.size();) {
        const auto k_First = i;
        while (i < f.m_Parameters.size() && f.m_Parameters[i].m_Type == Type{"bool"}) {
            ++i;
        }
        if (i - k_First > 1) {
            const auto& a = f.m_Parameters[k_First];
            const auto& b = f.m_Parameters[i - 1];
            Suggest(Idiom::AmbiguousBooleanParameters, {a.m_Span.m_Start, b.m_Span.m_End}, f.m_Span,
                    "adjacent public boolean parameters from " + a.m_Name + " to " + b.m_Name +
                        " hide intent at call sites. Consider named modes or options");
        }
        ++i;
    }
}
void QualityStatement(const Stmt& st, const Stmt* next) {
    if (st.m_Kind == Stmt::Kind::If && st.m_Condition) {
        const auto& test = *st.m_Condition;
        if (Enabled(Idiom::ConstantBooleanCondition) && test.m_Kind == Expr::Kind::Boolean &&
            (TextOf(m_Source, test.m_Span) == "true" || TextOf(m_Source, test.m_Span) == "false")) {
            Suggest(Idiom::ConstantBooleanCondition, test.m_Span, st.m_Span,
                    "literal condition always selects the same path");
        } else if (Enabled(Idiom::IdenticalBranchBodies) && PlainCondition(test) &&
                   !CommentIn(st.m_Span) &&
                   SameExit(Sole(st.m_Body.Get()), Sole(st.m_Otherwise.Get()))) {
            Suggest(Idiom::IdenticalBranchBodies, st.m_Span, st.m_Span,
                    "both branches return the same value. Check whether a case is missing");
        }
        return;
    }
    if (st.m_Kind != Stmt::Kind::Binding || st.m_Symbol < 0 || !st.m_Expr || st.m_AsyncLet ||
        st.m_DestructurePart || st.m_DestructureEnd || !ScalarValue(st.m_Type) || st.m_Name.Empty() ||
        st.m_Name[0] == '$' || st.m_Name[0] == '_' || st.m_Span.m_Start >= st.m_Expr->m_Span.m_Start) {
        return;
    }
    const Span k_Header{st.m_Span.m_Start, st.m_Expr->m_Span.m_Start};
    const auto k_Binding = TextOf(m_Source, k_Header);
    if (!k_Binding.starts_with(st.m_MutableBinding ? "var " : "let ")) {
        return;
    }
    if (st.m_MutableBinding && Enabled(Idiom::UnnecessaryMutability)) {
        const auto k_Use = m_UsedSymbols.Lookup(st.m_Symbol);
        if (k_Use && !k_Use->m_NeedsMutability && !UsedInInactiveBlock(st.m_Name.Str())) {
            Suggest(Idiom::UnnecessaryMutability, {k_Header.m_Start, k_Header.m_Start + 3}, st.m_Span,
                    "scalar local " + st.m_Name.Str() + " is never mutated. Consider let");
        }
    }
    if (Enabled(Idiom::ShadowedLocal)) {
        for (const auto& p : m_Enclosing->m_Parameters) {
            if (p.m_Symbol >= 0 && p.m_Symbol != st.m_Symbol && p.m_Name == st.m_Name.Str()) {
                Suggest(Idiom::ShadowedLocal, FindIdentSpan(m_Source, k_Header, st.m_Name), st.m_Span,
                        "local " + p.m_Name + " hides a parameter", {}, p.m_Span);
                break;
            }
        }
    }
    if (Enabled(Idiom::RedundantBinding) && !st.m_MutableBinding &&
        BoundValue(Returned(next), st.m_Symbol) && SimpleValue(*st.m_Expr) &&
        st.m_Type == st.m_Expr->m_Type && st.m_Type == m_Enclosing->m_Result &&
        k_Binding.find(':') == std::string_view::npos &&
        !CommentIn({st.m_Span.m_Start, next->m_Span.m_End}) && !UsedInInactiveBlock(st.m_Name.Str())) {
        Suggest(Idiom::RedundantBinding, st.m_Span, st.m_Span,
                "consider returning the scalar value directly", {}, next->m_Span);
    }
}
void QualityExpression(const Expr& e, Span statement) {
    if (e.m_Kind == Expr::Kind::Dereference && Enabled(Idiom::RedundantBorrow) && e.m_Args.size() == 1 &&
        ScalarValue(e.m_Type)) {
        const auto& operand = *e.m_Args.front();
        if (operand.m_Kind == Expr::Kind::Borrow && operand.m_Text == "&" && operand.m_Args.size() == 1 &&
            operand.m_Args.front()->m_Kind == Expr::Kind::Name && operand.m_Args.front()->m_Symbol >= 0 &&
            operand.m_Args.front()->m_Type == e.m_Type && TextOf(m_Source, e.m_Span).starts_with("*&")) {
            Suggest(Idiom::RedundantBorrow, e.m_Span, statement,
                    "read the local directly instead of dereferencing its shared borrow");
        }
    }
    if (e.m_Kind != Expr::Kind::Call || e.m_Args.empty()) {
        return;
    }
    if (m_LoopDepth && Enabled(Idiom::AllocationInLoop) &&
        (StandardCall(e, "ArrayList.with_capacity") ||
         StandardCall(e, "ArrayList.with_capacity_in") ||
         StandardCall(e, "ArrayList.try_with_capacity") ||
         StandardCall(e, "ArrayList.try_with_capacity_in")) &&
        !LiteralNumber(e.m_Args.front().Get(), 0)) {
        Suggest(Idiom::AllocationInLoop, e.m_Span, statement,
                "review repeated list allocation in this loop. Retain separate owners when needed");
    }
    if (Enabled(Idiom::UnnecessaryClone) && e.m_Args.size() == 1) {
        const auto& arg = *e.m_Args.front();
        if (arg.m_Kind != Expr::Kind::Borrow || arg.m_Args.size() != 1) {
            return;
        }
        const auto* value = arg.m_Args.front().Get();
        if (value->m_Kind == Expr::Kind::Temporary && value->m_Args.size() == 1) {
            value = value->m_Args.front().Get();
        }
        if (value->m_Kind == Expr::Kind::Call && StandardCall(*value, "String.clone") &&
            (StandardCall(e, "String.len") || StandardCall(e, "String.is_empty"))) {
            Suggest(Idiom::UnnecessaryClone, value->m_Span, statement,
                    "read the original string length without cloning the string");
        }
    }
}
