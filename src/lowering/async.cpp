// R9 steps 4 + 6 (docs/history.md#async 2.1, D1057-D1061): an `async fn` lowers as two
// functions. The fn itself is the constructor: it moves its arguments into a zeroed operation
// frame (state 0) and returns it. `<f>$op.poll` runs the body as a state machine over that
// frame: every local the body binds lives in a frame field (with its drop flag beside it), so it
// survives a suspension; each `let x = await child;` (async_transform made every await one) is a
// resume state that polls the child and returns `pending` until it is ready. Dropping the frame
// at any state drops exactly the slots whose flags are set (drop_async_frame).
#include "lowering/backend.hpp"

namespace crux::lowering {
namespace {
void collect_defers_expr(const Expr& e, std::vector<const Stmt*>& out, size_t depth);
void collect_defers_stmt(const Stmt& st, std::vector<const Stmt*>& out, size_t depth = 0) {
    if (st.kind == Stmt::Defer) {
        if (depth == 0) {
            out.push_back(&st);
        }
        if (st.body) {
            collect_defers_stmt(*st.body, out, depth + 1);
        }
        return;
    }
    if (st.kind == Stmt::IfLet) {
        if (st.condition) {
            collect_defers_expr(*st.condition, out, depth);
        }
        if (st.body) {
            collect_defers_stmt(*st.body, out, depth);
        }
        if (st.otherwise) {
            collect_defers_stmt(*st.otherwise, out, depth);
        }
        return;
    }
    if (st.kind == Stmt::Binding) {
        for (const E* e : {&st.expr, &st.condition, &st.place}) {
            if (*e) {
                collect_defers_expr(**e, out, depth);
            }
        }
        return;
    }
    if (st.kind == Stmt::If || st.kind == Stmt::While || st.kind == Stmt::For) {
        if (st.init) {
            collect_defers_stmt(*st.init, out, depth);
        }
        if (st.kind == Stmt::If && st.condition) {
            collect_defers_expr(*st.condition, out, depth);
        }
        if (st.kind != Stmt::If) {
            for (const E* e : {&st.expr, &st.condition, &st.place}) {
                if (*e) {
                    collect_defers_expr(**e, out, depth);
                }
            }
        }
        if (st.body) {
            collect_defers_stmt(*st.body, out, depth);
        }
        if (st.otherwise) {
            collect_defers_stmt(*st.otherwise, out, depth);
        }
        if (st.increment) {
            collect_defers_stmt(*st.increment, out, depth);
        }
        return;
    }
    if (st.kind == Stmt::Assign) {
        for (const E* e : {&st.expr, &st.place}) {
            if (*e) {
                collect_defers_expr(**e, out, depth);
            }
        }
        return;
    }
    for (const E* e : {&st.expr, &st.condition, &st.place}) {
        if (*e) {
            collect_defers_expr(**e, out, depth);
        }
    }
    for (const auto& inner : st.statements) {
        if (inner) {
            collect_defers_stmt(*inner, out, depth);
        }
    }
    for (const S* branch : {&st.init, &st.body, &st.otherwise, &st.increment}) {
        if (*branch) {
            collect_defers_stmt(**branch, out, depth);
        }
    }
}
void collect_defers_expr(const Expr& e, std::vector<const Stmt*>& out, size_t depth) {
    for (const auto& a : e.args) {
        if (a) {
            collect_defers_expr(*a, out, depth);
        }
    }
    for (const auto& arm : e.arms) {
        if (arm->guard) {
            collect_defers_expr(*arm->guard, out, depth);
        }
        if (arm->body) {
            collect_defers_stmt(*arm->body, out, depth);
        }
        if (arm->expr) {
            collect_defers_expr(*arm->expr, out, depth);
        }
    }
}
} // namespace
const Type& Backend::lowered_result(const Function& f) {
    return f.async_op ? f.async_op->type : f.result;
}
bool Backend::is_async_defer(const Stmt& st) {
    if (st.kind != Stmt::Defer || !st.body) {
        return false;
    }
    const Stmt* inner = st.body.get();
    return inner->kind != Stmt::Block && inner->expr && inner->expr->kind == Expr::Await &&
           !inner->expr->yield_value;
}
void Backend::lower_async_constructor(const Function& f) {
    const auto& op = *f.async_op;
    auto out = result_slot ? result_slot : fn.stack_slot("%opslot", ir(op.type));
    fn.memset0(out); // state 0, every drop flag clear
    for (const auto& slot : op.async_slots) {
        if (slot.symbol < 0) {
            continue;
        }
        const auto parameter =
            std::find_if(f.parameters.begin(), f.parameters.end(),
                         [&](const crux::Parameter& p) { return p.symbol == slot.symbol; });
        if (parameter == f.parameters.end()) {
            continue;
        }
        auto& local = locals.at(slot.symbol);
        copy(fn.field(out, slot.value), local.slot);
        if (slot.flag != SIZE_MAX) {
            // The frame owns the argument now: the constructor's own exit must not drop it.
            fn.store(fn.boolean(false), local.live);
            fn.store(fn.boolean(true), fn.field(out, slot.flag));
        }
    }
    cleanup_from(0);
    if (result_indirect) {
        fn.ret();
    } else if (result_slot) {
        fn.ret(direct_result());
    } else {
        fn.ret(fn.load(out));
    }
}
void Backend::lower_async_poll(const Function& p) {
    const auto& f = *p.async_body;
    const auto& op = *f.async_op;
    current_result = f.result;
    partial_moves = &f.partial_moves;
    auto& frame = async_frame.emplace();
    frame.body = &f;
    frame.passing = returning(p.result);
    frame.done = false;
    const auto self = fn.load(locals.at(p.parameters[0].symbol).slot);
    if (!f.generator) {
        frame.cx = fn.load(locals.at(p.parameters[1].symbol).slot);
    }
    const auto base = Addr::assume(self, ir(op.type));
    // Every frame address is computed here, in the entry block, so it dominates each resume.
    std::vector<const Stmt*> defers;
    if (f.body) {
        collect_defers_stmt(*f.body, defers);
    }
    frame.state = fn.field(base, 0);
    for (const auto& slot : op.async_slots) {
        if (slot.symbol == -1) {
            const auto& fname = op.fields[slot.value].name;
            if (fname == "$defer_cont") {
                frame.defer_cont = fn.field(base, slot.value);
            } else if (fname == "$result") {
                frame.result_buf = fn.field(base, slot.value);
                if (slot.flag != SIZE_MAX) {
                    frame.result_live = fn.field(base, slot.flag);
                }
            }
            continue;
        }
        if (slot.symbol <= -2 && slot.flag != SIZE_MAX) {
            const size_t idx = static_cast<size_t>(-2 - slot.symbol);
            if (idx < defers.size()) {
                frame.defer_flags.emplace(defers[idx], fn.field(base, slot.flag));
            }
            continue;
        }
        if (slot.symbol < 0) {
            continue;
        }
        Local local;
        local.slot = fn.field(base, slot.value);
        if (slot.flag != SIZE_MAX) {
            local.live = fn.field(base, slot.flag);
        }
        frame.slots.emplace(slot.symbol, local);
    }
    frame.poll_slot = result_slot ? result_slot : fn.stack_slot("%pollslot", ir(p.result));
    const bool empty = f.generator || (f.result.form == Type::Named && f.result.name == "void");
    frame.poll_payload = empty ? Addr{} : fn.field(frame.poll_slot, 1, 0);
    result_slot = (!empty && frame.result_buf.ptr) ? frame.result_buf : frame.poll_payload;
    result_indirect = false;
    const auto start = label(), invalid = label();
    const auto finished = f.generator ? label() : std::string();
    frame.resumes.reserve(op.async_states);
    std::vector<std::pair<Value, std::string>> cases;
    cases.reserve(op.async_states + 1);
    cases.emplace_back(fn.integer(types.i32(), "0"), start);
    for (size_t k = 1; k <= op.async_states; ++k) {
        frame.resumes.push_back(label());
        cases.emplace_back(fn.integer(types.i32(), std::to_string(k)), frame.resumes.back());
    }
    if (f.generator) {
        // D652: a finished generator keeps answering null (a fused iterator, like a for loop
        // that asks once more), not P0012.
        cases.emplace_back(fn.integer(types.i32(), std::to_string(Structure::async_done)),
                           finished);
    }
    frame.begun.assign(op.async_states, false);
    fn.switch_(fn.load(frame.state), invalid, cases);
    if (f.generator) {
        begin(finished);
        optional_none(frame.poll_slot, p.result);
        async_return();
    }
    // A poll after `ready` (or of a corrupted frame) is a contract violation (D1084).
    begin(invalid);
    guard(fn.boolean(true), "P0012", f.span);
    fn.unreachable();
    begin(start);
    for (size_t i = 0; i < f.parameters.size(); ++i) {
        const auto& parameter = f.parameters[i];
        auto& local = locals[parameter.symbol] = frame.slots.at(parameter.symbol);
        if (debug()) {
            debug_variable(parameter.name, parameter.span.start, parameter.type, local.slot.ptr, 0);
        }
        if (parameter.type.needs_cleanup()) {
            moved_slots(parameter.symbol);
            scopes.back().push_back(local_resource(parameter.symbol, parameter.type));
        }
    }
    statement(*f.body);
    if (!fn.ended()) {
        finish_return(); // falling off a void body completes the operation
    }
    emit_async_defers();
    // A resume state the body never reached (an await after a `return`) is dead.
    for (size_t k = 0; k < frame.resumes.size(); ++k) {
        if (!frame.begun[k]) {
            begin(frame.resumes[k]);
            fn.unreachable();
        }
    }
    async_frame.reset();
}
bool Backend::async_local(int symbol) {
    if (!async_frame) {
        return false;
    }
    const auto found = async_frame->slots.find(symbol);
    if (found == async_frame->slots.end()) {
        return false;
    }
    locals[symbol] = found->second;
    return true;
}
void Backend::async_return() {
    auto& frame = *async_frame;
    if (frame.passing == Passing::Indirect) {
        fn.ret();
    } else if (frame.passing == Passing::Direct) {
        const auto saved = result_slot;
        result_slot = frame.poll_slot;
        fn.ret(direct_result());
        result_slot = saved;
    } else {
        fn.ret(fn.load(frame.poll_slot));
    }
    fn.set_ended(true);
}
void Backend::async_complete() {
    auto& frame = *async_frame;
    if (frame.result_live.ptr) {
        fn.store(fn.boolean(true), frame.result_live);
    }
    flush_temporaries();
    cleanup_from(0);
    if (frame.result_buf.ptr && frame.poll_payload.ptr) {
        if (memory(frame.body->result)) {
            copy(frame.poll_payload, frame.result_buf);
        } else {
            fn.store(fn.load(frame.result_buf), frame.poll_payload);
        }
        if (frame.result_live.ptr) {
            fn.store(fn.boolean(false), frame.result_live);
        }
    }
    if (frame.body->generator) {
        optional_none(frame.poll_slot, Type::compose(Type::Optional, frame.body->result));
    } else {
        fn.store(fn.integer(types.i32(), "0"), fn.field(frame.poll_slot, 0));
    }
    fn.store(fn.integer(types.i32(), std::to_string(Structure::async_done)), frame.state);
    async_return();
}
void Backend::async_return_statement(const Stmt& st) {
    if (st.expr) {
        if (st.expr->type.form == Type::Named && st.expr->type.name == "void") {
            expression(*st.expr);
        } else if (memory(st.expr->type)) {
            into(*st.expr, result_slot);
        } else {
            fn.store(expression(*st.expr), result_slot);
        }
        consume(*st.expr);
    }
    async_complete();
}
void Backend::await_binding(const Stmt& st, bool shielded) {
    auto& frame = *async_frame;
    const auto& awaited = *st.expr;
    const auto& operand = *awaited.args[0];
    const size_t k = ++frame.next_state;
    if (k > frame.resumes.size()) {
        throw std::logic_error("internal error: more await states than the transform counted");
    }
    local_slot(st.symbol, st.type);
    if (awaited.yield_value) {
        yield_binding(k, operand);
        return;
    }
    const bool owned = !operand.is_place;
    if (owned) {
        // The child operation lives in its frame slot until it is ready (or the frame drops).
        local_slot(awaited.symbol, operand.type);
        const auto& child = locals.at(awaited.symbol);
        into(operand, child.slot);
        consume(operand);
        if (operand.type.needs_cleanup()) {
            fn.store(fn.boolean(true), child.live);
        }
        flush_temporaries();
    }
    const auto& resume = frame.resumes[k - 1];
    frame.begun[k - 1] = true;
    fn.jump(resume);
    begin(resume);
    if (options.debug == LoweringOptions::Debug::Full) {
        // A resume enters here from the dispatch switch, past every earlier declaration: the
        // frame locals declared so far are declared again (H1 rule: debuggable after a resume).
        const auto replay = frame.declared;
        for (const auto& variable : replay) {
            const auto [line, column] = source->position(variable.at);
            sink.debug_variable(variable.name, line, column, *debug_type(variable.type),
                                variable.storage, 0);
        }
    }
    const auto child = owned ? locals.at(awaited.symbol).slot : address(operand);
    const auto& poll_fn = *partition.functions.at(awaited.link_name);
    const auto& callee = module.callee(awaited.link_name);
    const auto polled = scratch(poll_fn.result);
    const Structure* cx_struct = shielded ? program.lang_struct(LangItem::Context) : nullptr;
    size_t scope_idx = SIZE_MAX;
    size_t shield_idx = SIZE_MAX;
    Type scope_type;
    if (cx_struct) {
        for (size_t i = 0; i < cx_struct->fields.size(); ++i) {
            if (cx_struct->fields[i].name == "scope") {
                scope_idx = i;
                scope_type = cx_struct->fields[i].type;
            } else if (cx_struct->fields[i].name == "shielded_active") {
                shield_idx = i;
            }
        }
    }
    const bool use_shield =
        shielded && cx_struct && scope_idx != SIZE_MAX && shield_idx != SIZE_MAX;
    Addr cx_scope, cx_shield, saved_scope;
    Value prev_shield;
    if (use_shield) {
        const Addr cx_addr = Addr::assume(frame.cx, ir(cx_struct->type));
        cx_scope = fn.field(cx_addr, scope_idx);
        cx_shield = fn.field(cx_addr, shield_idx);
        saved_scope = scratch(scope_type);
        copy(saved_scope, cx_scope);
        fn.memset0(cx_scope);
        prev_shield = fn.load(cx_shield);
        fn.store(fn.boolean(true), cx_shield);
    }
    const auto value =
        fn.call(callee, {Arg(child.value(types)), Arg(frame.cx)}, callee.sret ? &polled : nullptr);
    if (!callee.sret && value) {
        if (returning(poll_fn.result) == Passing::Direct) {
            fn.store_leaves(*value, polled);
        } else {
            fn.store(*value, polled);
        }
    }
    if (use_shield) {
        if (scope_type.needs_cleanup()) {
            drop_at(scope_type, cx_scope);
        }
        copy(cx_scope, saved_scope);
    }
    const auto pending =
        fn.icmp(Pred::Eq, fn.load(fn.field(polled, 0)), fn.integer(types.i32(), "1"));
    const auto suspend = label(), ready = label();
    fn.br(pending, suspend, ready);
    begin(suspend);
    if (use_shield) {
        fn.store(fn.boolean(true), cx_shield);
    }
    fn.store(fn.integer(types.i32(), std::to_string(k)), frame.state);
    fn.store(fn.integer(types.i32(), "1"), fn.field(frame.poll_slot, 0));
    async_return();
    begin(ready);
    if (use_shield) {
        fn.store(prev_shield, cx_shield);
    }
    const auto& local = locals.at(st.symbol);
    if (!(st.type.form == Type::Named && st.type.name == "void")) {
        const auto payload = fn.field(polled, 1, 0);
        if (memory(st.type)) {
            copy(local.slot, payload);
        } else {
            fn.store(fn.load(payload), local.slot);
        }
    }
    if (owned && operand.type.needs_cleanup()) {
        const auto& done = locals.at(awaited.symbol);
        fn.store(fn.boolean(false), done.live);
        drop_at(operand.type, done.slot);
    }
    if (debug()) {
        debug_variable(st.name, st.span.start, st.type, local.slot.ptr, 0);
    }
    if (st.type.needs_cleanup()) {
        fn.store(fn.boolean(true), local.live);
        reset_moved(st.symbol);
        scopes.back().push_back(local_resource(st.symbol, st.type));
    }
    flush_temporaries();
}
void Backend::emit_async_defers() {
    auto& frame = *async_frame;
    for (const auto& target : frame.async_defer_order) {
        if (!target.defer_stmt || target.continuations.empty()) {
            continue;
        }
        const Stmt& st = *target.defer_stmt;
        const Stmt* inner = st.body.get();
        if (!inner || inner->kind == Stmt::Block || !inner->expr ||
            inner->expr->kind != Expr::Await) {
            continue;
        }
        begin(target.entry_label);
        fn.set_ended(false);
        fn.store(fn.boolean(false), deferred_calls.at(&st).flag);
        const auto saved_temps = std::move(owned_temporaries);
        const auto saved_pending = std::move(pending_temporaries);
        owned_temporaries.clear();
        pending_temporaries.clear();
        scopes.emplace_back();
        await_binding(*inner, true);
        if (!fn.ended()) {
            cleanup_from(scopes.size() - 1);
        } else {
            fn.set_ended(false);
        }
        scopes.pop_back();
        owned_temporaries = std::move(saved_temps);
        pending_temporaries = std::move(saved_pending);
        std::vector<std::pair<Value, std::string>> cases;
        cases.reserve(target.continuations.size());
        for (const auto& cont : target.continuations) {
            cases.emplace_back(fn.integer(types.i32(), std::to_string(cont.id)), cont.cont_label);
        }
        const auto bad = label();
        fn.switch_(fn.load(frame.defer_cont), bad, cases);
        begin(bad);
        fn.unreachable();
    }
    fn.set_ended(true);
}
// R9 step 8 (D652): `yield v;` (the transform made it `let $awaitN = yield v;`): `next` returns
// Some(v) with the frame at resume state k, and the next call continues after the yield.
void Backend::yield_binding(size_t k, const Expr& operand) {
    auto& frame = *async_frame;
    const auto item = Type::compose(Type::Optional, frame.body->result);
    if (!item.null_niche()) {
        fn.store(fn.boolean(true), fn.field(frame.poll_slot, 0));
    }
    into(operand, optional_payload(frame.poll_slot, item));
    consume(operand);
    flush_temporaries();
    fn.store(fn.integer(types.i32(), std::to_string(k)), frame.state);
    async_return();
    const auto& resume = frame.resumes[k - 1];
    frame.begun[k - 1] = true;
    begin(resume);
    if (options.debug == LoweringOptions::Debug::Full) {
        const auto replay = frame.declared; // H1 rule: debuggable after a resume
        for (const auto& variable : replay) {
            const auto [line, column] = source->position(variable.at);
            sink.debug_variable(variable.name, line, column, *debug_type(variable.type),
                                variable.storage, 0);
        }
    }
}
void Backend::drop_async_frame(const Structure& op, const Addr& object) {
    std::vector<const Stmt*> defers;
    if (op.async_fn && op.async_fn->body) {
        collect_defers_stmt(*op.async_fn->body, defers);
    }
    const bool has_defers =
        !defers.empty() &&
        std::any_of(op.async_slots.begin(), op.async_slots.end(), [&](const Structure::AsyncSlot& s) {
            if (s.symbol > -2 || s.flag == SIZE_MAX) {
                return false;
            }
            const size_t idx = static_cast<size_t>(-2 - s.symbol);
            return idx < defers.size() && !is_async_defer(*defers[idx]);
        });
    if (has_defers) {
        const auto saved_frame = std::move(async_frame);
        const auto saved_locals = std::move(locals);
        const auto saved_partial = partial_moves;
        const auto saved_deferred = std::move(deferred_calls);
        const auto saved_scopes = std::move(scopes);
        const auto saved_pending = std::move(pending_temporaries);
        const auto saved_temps = std::move(owned_temporaries);
        const bool saved_artificial = in_artificial;
        const bool saved_async_drop = in_async_drop;
        const size_t saved_unit = current_unit;
        Source* const saved_source = source;
        const Addr saved_source_global = source_global;
        auto saved_projections = std::move(projections);
        projections.clear();
        size_t op_unit = SIZE_MAX;
        for (size_t u = 0; u < program.units.size(); ++u) {
            if (program.units[u].get() == op.generic_unit ||
                (!op.generic_unit && program.units[u]->module.name == op.module_name)) {
                op_unit = u;
                break;
            }
        }
        if (op_unit < program.units.size()) {
            const auto& unit = *program.units[op_unit];
            current_unit = op_unit;
            source = unit.source;
            auto& drop_file = drop_sources[op_unit];
            if (!drop_file) {
                const auto path = remap_path(
                    unit.runtime_path.empty() ? unit.source->path : unit.runtime_path,
                    options.remap);
                const std::string src_sym = (cgu.std_instances || unit.shipped_std)
                                                ? "@.source.drop." + unit.module.name
                                                : "@.source.drop." + std::to_string(op_unit);
                drop_file = module.global(src_sym, "private unnamed_addr constant",
                                          types.array(path.size() + 1, types.i8()),
                                          Init::bytes(path));
            }
            source_global = drop_file;
        }
        async_frame.reset();
        locals.clear();
        deferred_calls.clear();
        scopes.clear();
        pending_temporaries.clear();
        owned_temporaries.clear();
        in_artificial = true;
        in_async_drop = true;
        auto& frame = async_frame.emplace();
        frame.body = op.async_fn;
        partial_moves = &op.async_fn->partial_moves;
        for (const auto& slot : op.async_slots) {
            if (slot.symbol >= 0) {
                Local local;
                local.slot = fn.field(object, slot.value);
                if (slot.flag != SIZE_MAX) {
                    local.live = fn.field(object, slot.flag);
                }
                frame.slots.emplace(slot.symbol, local);
                locals.emplace(slot.symbol, local);
                if (op.fields[slot.value].type.needs_cleanup()) {
                    moved_slots(slot.symbol);
                }
            } else if (slot.symbol <= -2 && slot.flag != SIZE_MAX) {
                const size_t idx = static_cast<size_t>(-2 - slot.symbol);
                if (idx < defers.size() && !is_async_defer(*defers[idx])) {
                    deferred_calls.emplace(defers[idx],
                                           DeferredSlot{fn.field(object, slot.flag), {}, {}});
                }
            }
        }
        for (size_t i = op.async_slots.size(); i > 0; --i) {
            const auto& slot = op.async_slots[i - 1];
            if (slot.symbol <= -2 && slot.flag != SIZE_MAX) {
                const size_t idx = static_cast<size_t>(-2 - slot.symbol);
                if (idx < defers.size()) {
                    if (is_async_defer(*defers[idx])) {
                        fn.store(fn.boolean(false), fn.field(object, slot.flag));
                    } else {
                        cleanup_deferred(*defers[idx]);
                    }
                }
                continue;
            }
            if (slot.flag == SIZE_MAX) {
                continue;
            }
            ResourceSlot resource{fn.field(object, slot.value), fn.field(object, slot.flag),
                                  op.fields[slot.value].type};
            guarded_drop(resource);
        }
        projections = std::move(saved_projections);
        source_global = saved_source_global;
        source = saved_source;
        current_unit = saved_unit;
        in_async_drop = saved_async_drop;
        in_artificial = saved_artificial;
        async_frame = std::move(saved_frame);
        locals = std::move(saved_locals);
        partial_moves = saved_partial;
        deferred_calls = std::move(saved_deferred);
        scopes = std::move(saved_scopes);
        pending_temporaries = std::move(saved_pending);
        owned_temporaries = std::move(saved_temps);
        return;
    }
    for (size_t i = op.async_slots.size(); i > 0; --i) {
        const auto& slot = op.async_slots[i - 1];
        if (slot.flag == SIZE_MAX || slot.symbol <= -2) {
            continue;
        }
        ResourceSlot resource{fn.field(object, slot.value), fn.field(object, slot.flag),
                              op.fields[slot.value].type};
        guarded_drop(resource);
    }
}
} // namespace crux::lowering
