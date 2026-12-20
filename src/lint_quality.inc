// First-party checks use the same checked tree and symbol identities as the idiom lints.
// Never infer whether a rewrite is safe from a name alone.
void boolean_parameters(const Function& f) {
    if (!f.public_symbol || !f.body || f.c_abi != Function::CAbi::None || f.test || f.bench ||
        f.builtin || f.placeholder || f.name.starts_with('$') || conformance_fns.contains(&f) ||
        f.conformance_statement || f.bound_interface || f.dyn_interface) {
        return;
    }
    for (size_t i = 0; i < f.parameters.size();) {
        const auto first = i;
        while (i < f.parameters.size() && f.parameters[i].type == Type{"bool"}) {
            ++i;
        }
        if (i - first > 1) {
            const auto& a = f.parameters[first];
            const auto& b = f.parameters[i - 1];
            suggest(Idiom::ambiguous_boolean_parameters, {a.span.m_Start, b.span.m_End}, f.span,
                    "adjacent public boolean parameters from " + a.name + " to " + b.name +
                        " hide intent at call sites. Consider named modes or options");
        }
        ++i;
    }
}
void quality_statement(const Stmt& st, const Stmt* next) {
    if (st.kind == Stmt::If && st.condition) {
        const auto& test = *st.condition;
        if (enabled(Idiom::constant_boolean_condition) && test.kind == Expr::Boolean &&
            (text_of(source, test.span) == "true" || text_of(source, test.span) == "false")) {
            suggest(Idiom::constant_boolean_condition, test.span, st.span,
                    "literal condition always selects the same path");
        } else if (enabled(Idiom::identical_branch_bodies) && plain_condition(test) &&
                   !comment_in(st.span) &&
                   same_exit(sole(st.body.get()), sole(st.otherwise.get()))) {
            suggest(Idiom::identical_branch_bodies, st.span, st.span,
                    "both branches return the same value. Check whether a case is missing");
        }
        return;
    }
    if (st.kind != Stmt::Binding || st.symbol < 0 || !st.expr || st.async_let ||
        st.destructure_part || st.destructure_end || !scalar_value(st.type) || st.name.Empty() ||
        st.name[0] == '$' || st.name[0] == '_' || st.span.m_Start >= st.expr->span.m_Start) {
        return;
    }
    const Span header{st.span.m_Start, st.expr->span.m_Start};
    const auto binding = text_of(source, header);
    if (!binding.starts_with(st.mutable_binding ? "var " : "let ")) {
        return;
    }
    if (st.mutable_binding && enabled(Idiom::unnecessary_mutability)) {
        const auto use = used_symbols.lookup(st.symbol);
        if (use && !use->needs_mutability && !used_in_inactive_block(st.name.Str())) {
            suggest(Idiom::unnecessary_mutability, {header.m_Start, header.m_Start + 3}, st.span,
                    "scalar local " + st.name.Str() + " is never mutated. Consider let");
        }
    }
    if (enabled(Idiom::shadowed_local)) {
        for (const auto& p : enclosing->parameters) {
            if (p.symbol >= 0 && p.symbol != st.symbol && p.name == st.name.Str()) {
                suggest(Idiom::shadowed_local, find_ident_span(source, header, st.name), st.span,
                        "local " + p.name + " hides a parameter", {}, p.span);
                break;
            }
        }
    }
    if (enabled(Idiom::redundant_binding) && !st.mutable_binding &&
        bound_value(returned(next), st.symbol) && simple_value(*st.expr) &&
        st.type == st.expr->type && st.type == enclosing->result &&
        binding.find(':') == std::string_view::npos &&
        !comment_in({st.span.m_Start, next->span.m_End}) && !used_in_inactive_block(st.name.Str())) {
        suggest(Idiom::redundant_binding, st.span, st.span,
                "consider returning the scalar value directly", {}, next->span);
    }
}
void quality_expression(const Expr& e, Span statement) {
    if (e.kind == Expr::Dereference && enabled(Idiom::redundant_borrow) && e.args.size() == 1 &&
        scalar_value(e.type)) {
        const auto& operand = *e.args.front();
        if (operand.kind == Expr::Borrow && operand.text == "&" && operand.args.size() == 1 &&
            operand.args.front()->kind == Expr::Name && operand.args.front()->symbol >= 0 &&
            operand.args.front()->type == e.type && text_of(source, e.span).starts_with("*&")) {
            suggest(Idiom::redundant_borrow, e.span, statement,
                    "read the local directly instead of dereferencing its shared borrow");
        }
    }
    if (e.kind != Expr::Call || e.args.empty()) {
        return;
    }
    if (loop_depth && enabled(Idiom::allocation_in_loop) &&
        (standard_call(e, "ArrayList.with_capacity") ||
         standard_call(e, "ArrayList.with_capacity_in") ||
         standard_call(e, "ArrayList.try_with_capacity") ||
         standard_call(e, "ArrayList.try_with_capacity_in")) &&
        !literal_number(e.args.front().get(), 0)) {
        suggest(Idiom::allocation_in_loop, e.span, statement,
                "review repeated list allocation in this loop. Retain separate owners when needed");
    }
    if (enabled(Idiom::unnecessary_clone) && e.args.size() == 1) {
        const auto& arg = *e.args.front();
        if (arg.kind != Expr::Borrow || arg.args.size() != 1) {
            return;
        }
        const auto* value = arg.args.front().get();
        if (value->kind == Expr::Temporary && value->args.size() == 1) {
            value = value->args.front().get();
        }
        if (value->kind == Expr::Call && standard_call(*value, "String.clone") &&
            (standard_call(e, "String.len") || standard_call(e, "String.is_empty"))) {
            suggest(Idiom::unnecessary_clone, value->span, statement,
                    "read the original string length without cloning the string");
        }
    }
}
